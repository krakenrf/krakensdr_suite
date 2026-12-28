# KrakenSDR IQ recordings (SigMF)

The 📼 IQ & Audio Recorder (sidebar) writes coherent multi-antenna IQ
recordings - or, in independent / wideband scan mode, one recording per
tuner at its own frequency (*Independent tuners* below) - in the open [SigMF](https://sigmf.org) format (specification
1.2). This file describes the layout and every field it writes, so the
recordings can be read by other software (and other software's recordings
played here).

## Why a collection + an archive

A KrakenSDR records 5 (up to 8) channels that only mean something together:
the phases between them carry the direction. SigMF offers two ways to store
several channels:

- `core:num_channels`: all channels interleaved sample by sample in ONE
  dataset. The spec says it is meant for audio / oscilloscope channels and
  recommends Collections for multi-channel IQ.
- a **Collection** (`.sigmf-collection`): one ordinary SigMF Recording per
  channel, plus a small file naming them in order with the SHA-512 of each
  metadata file - the spec's answer for "multiple channels from a phased
  array". Each antenna's file is a normal single-channel SigMF Recording
  that any SigMF tool (inspectrum, GNU Radio, sigmf-python ...) opens alone.

The recorder uses a **Collection**, kept together in **one folder** per
recording. For **transport** the folder is packed into one **SigMF Archive**
(`<name>.sigmf` = a POSIX.1-2001 tar file, uncompressed, holding the same
folder). The archive is made on the fly by the download - the recording is
never stored twice on the receiver - and is what the receiver accepts as an
upload. Uncompressed tar members are contiguous, so the receiver plays an
archive in place (memory-mapped, nothing extracted); files of 8 GiB and more
get a pax header (POSIX.1-2001), as the spec's tar format allows.

```
iq_20261016_181503_433_920MHz/                    the recording's folder
  iq_20261016_181503_433_920MHz.sigmf-collection    the antennas, in order + SHA-512s
  iq_20261016_181503_433_920MHz_ch0.sigmf-meta      antenna 0 (ANT0)
  iq_20261016_181503_433_920MHz_ch0.sigmf-data
  iq_20261016_181503_433_920MHz_ch1.sigmf-meta      antenna 1 ...
  iq_20261016_181503_433_920MHz_ch1.sigmf-data
  ...

iq_20261016_181503_433_920MHz.sigmf               the download: a tar of that folder
```

## Two kinds of IQ recording

| `krakensdr:format` | What | Datatype | Rate | Data rate (5 antennas) |
|---|---|---|---|---|
| `full` | heimdall's 8091 stream itself: the whole 2.4 MHz, already phase-calibrated (the bytes as they arrive) | `cu8` | 2.4 MHz | 24 MB/s |
| `band` | one VFO's band, decimated by the receiver (the VFO's bandwidth option) | `ci16_le`, `krakensdr:iq_scale` 8192 counts = the tuner's full scale (see *VFO band levels*) | 2.4 MHz / N | e.g. 1 MB/s at 50 kHz |

An SD card takes roughly 8-20 MB/s: a full-band recording is buffered in
memory and written after it ends (only short ones fit; the recorder refuses
a length the buffer can't cover once the drive's speed is known - "Test
write speed" or an earlier recording). Use the VFO band or a USB SSD for
long recordings.

## Independent tuners

In **independent** mode (and the **wideband scan**) every tuner is a
receiver of its own: its own frequency and gain, no phase calibration, no
array. The recorder takes the same layout there - one recording per tuner
chosen (`<name>_ch<k>`, `spatial:channel_index` = the tuner), one
collection - with these differences:

- `"krakensdr:mode": "independent"` (or `"wideband_scan"`) in every
  metadata file's global and in the collection; `core:description` and
  `core:hw` say "tuner" (no "coherent"). A file without the key is
  coherent (every recording before 2026-12-19, krakensdr 1.1.0).
- Each file's `core:frequency` is its own tuner's: exact in Hz in
  independent mode (the frequency asked for, when heimdall's header
  agrees), heimdall's header value in the wideband scan. A retune of one
  tuner starts a capture segment in every file (all files keep the same
  segment boundaries); only the retuned tuner's frequency changes.
  heimdall sends no retuning flag for one tuner, so a few milliseconds
  of settling after the retune stay in the recording.
- A **VFO band** is the VFO's own tuner only (the VFO decimates just
  that one): one file, `<name>_ch<tuner>`; the antenna choice doesn't
  apply.
- No `krakensdr:array_commands` and every `spatial:element_geometry`
  point `{"unknown": true}`: the tuners need not be one array.
- The recording stops when the operating mode changes ("the operating
  mode changed"). Sweep mode records no IQ (the tuners hop).

**Playback** of such a recording runs the receiver in independent mode
(the 8091 header's 0x800 flag, each channel at its file's frequency): one
pane per tuner, no DoA; the Mode can't be changed while it plays.

## Per-antenna metadata (`<name>_ch<k>.sigmf-meta`)

```json
{"global": {
   "core:datatype": "cu8",                  "ci16_le" for a VFO band
   "core:sample_rate": 2400000.0,
   "core:version": "1.2.0",
   "core:description": "KrakenSDR coherent IQ recording, antenna 1 of 5 (ANT1), full band 2.4 MHz - <notes>",
   "core:author": "<station ID>",
   "core:recorder": "KrakenSDR kraken_doa",
   "core:hw": "KrakenSDR, 5 coherent RTL-SDR (R820T) channels, heimdall_v2 phase calibration",
   "core:collection": "<name>",
   "core:sha512": "<the dataset's SHA-512>",  written when the recording ends
   "core:extensions": [{"name": "spatial", "version": "1.1.0", "optional": true},
                       {"name": "krakensdr", "version": "1.2.0", "optional": true}],
   "core:geolocation": {"type": "Point", "coordinates": [lon, lat]},   with "save the station's position"
   "spatial:num_elements": 5,
   "spatial:channel_index": 1,
   "krakensdr:format": "full",
   "krakensdr:mode": "coherent",               independent | wideband_scan: see Independent tuners
   "krakensdr:iq_scale": 8192,                 VFO band only: counts per tuner full scale
   "krakensdr:vfo_gain": 99.9681,              VFO band only: the VFO's gain, divided out (see below)
   "krakensdr:bandwidth_hz": 24000             VFO band only: the band's width, Hz
 },
 "captures": [ { "core:sample_start": 0, "core:global_index": 0,
                 "core:frequency": 433920000,          tuner centre (full) / the VFO's centre (band), Hz
                 "core:datetime": "2026-10-16T05:15:03.124Z",
                 "spatial:aperture_azimuth": 45.0,     the station's heading, when known
                 "krakensdr:gain_db": 49.6,            this antenna's gain
                 "krakensdr:phase_state": 4,           heimdall's phase calibration state (4 = converged)
                 "krakensdr:noise_source": false },
               ... ],
 "annotations": []}
```

A new **capture segment** starts when the frequency or a gain changes, when
heimdall's calibration state changes between converged and not, at every
**noise-source calibration burst** (those segments carry
`"spatial:calibration": {"caltype": "other", "cal_geometry": {"unknown": true}}`
and `krakensdr:noise_source` true - the samples are the calibration noise,
not the antennas; playback raises heimdall's noise flag so the DoA holds
exactly as it did live) and after a **gap**: samples heimdall marked as
retuning (noise) are not recorded, and `core:global_index` counts them
(`global_index - sample_start` = samples missing before that segment).

## VFO band levels

A VFO band recording's samples are at the **tuner's level**: `sample /
krakensdr:iq_scale` is the band as the tuner delivered it, 1.0 = the 8-bit
tuner's full scale (a byte of 0 or 255, i.e. +-127.5 around 127.5) - the same
units as a full-band `cu8` file's `(byte - 127.5) / 127.5`. A tone of -20 dBFS
on the tuner is 819 counts (8192 x 0.1) at every bandwidth.

The receiver's VFO decimator has a gain: its filters pass a band of B Hz out
of 2.4 MHz with a gain of about 2.4 MHz / B (x100 at 24 kHz - the noise
outside the band is gone, so the band's level rises). The recorder divides it
out and writes the exact value it divided by as `krakensdr:vfo_gain`. Nothing
an 8-bit tuner can deliver clips: no input can drive the decimator past 2.52 x
full scale in I or Q (20.6k counts of 32767); the worst input built for it
reaches 2.30 x, a saturated tone 1.27 - 1.84 x. The price is the 16 bits'
rounding in a narrow band: it adds to the tuner's own noise +0.57 dB at 1 kHz
over an RTL-SDR's quietest floor (0.5 LSB rms; +0.77 dB at 0.25 LSB), +0.3 dB
at 2 kHz, at most 0.17 dB from 5 kHz and 0.06 dB from 12.5 kHz - a weak
signal in a 1 kHz band loses up to ~0.6 dB of SNR (12288 counts would halve
that, but leave no headroom over the 2.52 x bound). A band can peak above
8192 counts (a saturated tuner); the receiver's playback, an 8-bit stream
again, clips such a band at the
tuner's full scale (a saturated tone plays ~1.1 dB under its live level; the
file itself holds it unclipped).

**Older band recordings** (made before 2026-12-05: no `krakensdr:vfo_gain` or
`krakensdr:bandwidth_hz` key in the stream metadata, `krakensdr:iq_scale`
16384, the krakensdr extension 1.0.0) hold the VFO's
samples WITH its gain: `sample / 16384` is the tuner's level x G, G the gain
of the width B they were recorded at (about 2.4 MHz / B). Anything above 2 /
G of the tuner's full scale was clipped at +-32767 - at 24 kHz everything
above -34 dBFS, and at a high gain the noise itself; count the samples at
+-32767 before using such a file. Clipped samples cannot be repaired.

What an older band recording carries of its width:

- the receiver's own folder (and its download): the collection's
  `krakensdr:band` `bandwidth_hz` (exact), and "VFO D<n> band <x> kHz" in
  every `core:description` (0.1 kHz);
- a Send IQ archive of it: one antenna - no collection, the stream's
  `core:description` only; several - a collection whose `krakensdr:band`
  has `offset_hz` and `tuner_hz` but no width (Send IQ adds `bandwidth_hz`
  since 2026-12-05), with the recording's description.

The receiver's playback divides G out of such a file, so it plays at the level
it was received at, like a new one. An older band recording is, exactly:
`krakensdr:format` band, `ci16`, `krakensdr:iq_scale` 16384 and NO
`krakensdr:vfo_gain` key in the (first) stream's metadata. A file with the key
is never divided again, even when its value is unusable (not a number, NaN, <
0.5 or > 2400: the samples are taken as normalised). G is the recorder's own
gain function of the width, clamped to 1 .. 2400; the width (through the VFO's
limits, 1 kHz - 2.4 MHz) from the metadata, first found:

| Where | Off by |
|---|---|
| the collection's `krakensdr:band` `bandwidth_hz` | exact |
| the stream's `krakensdr:bandwidth_hz` (new files only - not used for an old one in practice) | exact |
| "VFO D<n> band <x> kHz" in `core:description` | 0.1 kHz: at most 0.43 dB at 1 - 5 kHz, 0.08 dB from 5 kHz, exact for whole-kHz widths |
| 2.4 MHz / the sample rate | only when neither is there (a replaced description). Exact for a width that fills its rate (12, 24, 25 kHz ...); a custom one plays loud: +1.25 dB at 13 kHz (15 kS/s), at most +1.6 dB below 25 kHz, +1.9 dB below 100 kHz, +2.5 dB below 600 kHz, +3.5 dB to 1.2 MHz and +6.0 dB above (1.2 - 2.4 MHz, all at 2.4 MS/s) |

A known width is always used as it is, never replaced by the rate's; the VFO
snapshot (`krakensdr:vfos`) is never used (the VFO may have changed since).
Nothing is guessed from the samples. What clipped stays clipped: after the
division a clipped sample sits at 2 / G of the tuner's full scale (-34 dBFS
at 24 kHz), so a transmission that clipped plays far quieter than it was
received - the level of anything that did not clip is right. Foreign
recordings and full-band ones are read as before. The playback's status
names what it divided (`rec.vfo_gain_divided`, `rec.vfo_gain_from`: band /
meta / description / rate).

Tell them apart by the `krakensdr:vfo_gain` key in each stream's metadata,
not by the extension's version: Send IQ to KrakenRF sends each stream's
metadata with the version it names but writes a new collection (version
1.1.0) for an older recording too.

```python
import json, numpy as np
g = json.load(open('name_ch0.sigmf-meta'))['global']
d = np.fromfile('name_ch0.sigmf-data', '<i2').astype(np.float32)
x = (d[0::2] + 1j * d[1::2]) / g['krakensdr:iq_scale']   # the tuner's level (full scale 1.0)
if g.get('krakensdr:format') == 'band' and 'krakensdr:vfo_gain' not in g and g['krakensdr:iq_scale'] == 16384:
    x /= 2.4e6 / bandwidth_hz      # an older band: B as above (within 0.4 % of the exact gain: worst -0.39 % at 1920 Hz)
```

## The collection (`<name>.sigmf-collection`)

```json
{"collection": {
   "core:version": "1.2.0",
   "core:description": "KrakenSDR coherent IQ recording: 5 antennas, full band 2.4 MHz - <notes>",
   "core:author": "<station ID>",
   "core:extensions": [ ...as above... ],
   "core:streams": [{"name": "<name>_ch0", "hash": "<SHA-512 of <name>_ch0.sigmf-meta>"}, ...],
   "spatial:element_geometry": [{"point": [0.12, 0.0, 0.0]}, ...],     metres, see below
   "krakensdr:format": "full",
   "krakensdr:mode": "coherent",
   "krakensdr:channels": 5,
   "krakensdr:start": "2026-10-16T05:15:03.127Z",
   "krakensdr:seconds": 10.0,
   "krakensdr:complete": true,                 false while being written, after a crash, or when the drive lost data (stop_reason says so)
   "krakensdr:stop_reason": "time limit",      stopped | the drive is full ... | the stream from heimdall was interrupted | kraken_doa shut down
   "krakensdr:gap_samples": 0,                 only when samples were left out
   "krakensdr:array_commands": ["TOPOLOGY:UCA", "RADIUS:120", "SPACING:30", "ULA_MODE:BOTH", ...],
   "krakensdr:vfos": "DECIMATORS:0|100000.00,7,NBFM,...",   the VFOs at the start
   "krakensdr:band": {"vfo": 1, "offset_hz": -300000.0, "bandwidth_hz": 50000.0,
                      "tuner_hz": 433920000, "decimation": 48},   VFO band only
   "krakensdr:receiver": {"kerberos": false, "wideband_variant": false},
   "krakensdr:station": {"id": "...", "lat": 51.4779, "lon": -0.0015, "heading": 45.0, "source": "gps"},
   "krakensdr:track": [[t_s, lat, lon, heading], ...]   a moving station (GPS), ~1 Hz
 }}
```

`spatial:element_geometry` is in the **receiver's own frame**: x towards
ANT0 (the array's front), y to the left, z up, metres - the frame the
receiver's MUSIC uses (a UCA wired clockwise: ANT1 at -72°; a ULA along x
from ANT0). `krakensdr:array_commands` are the receiver's own array settings
at the start, exactly as its settings store keeps them - the playback puts
them back.

**Some of the antennas** (the Recorder's Antennas: e.g. 0 and 4): one
recording per antenna chosen, each named `<name>_ch<k>` by its antenna
number, with `spatial:channel_index` = that number and `spatial:num_elements`
= the whole array. The collection lists only those streams, their
`spatial:element_geometry` points (the whole array's points of those
antennas), `"krakensdr:antennas": [0, 4]` and
`"krakensdr:array_elements": 5`; its `krakensdr:array_commands` is empty
(they describe the whole array), so the playback sets the recorded antennas'
positions up as a custom array. `krakensdr:station` / `krakensdr:track` (and `core:geolocation`)
are only written with "Include the station position" ticked
(default on): leave it off before sharing a recording if the position is
private.

## A recording sent to KrakenRF

"Upload IQ to KrakenRF" sends the antennas chosen as an archive of this
form, without the station, its position, heading and track. What the user
wrote in the dialog is in the archive too, in every `.sigmf-meta`'s `global`
and in the collection (several antennas):

```json
"core:description": "KrakenSDR coherent IQ recording, antenna 0 of 5 (ANT0), full band 2.4 MHz - For KrakenRF: <the description, one line, 300 bytes at most>",
"krakensdr:submission": {"purpose": "sigid",            "decoder" (a decoder request) | "sigid" (Signal ID training)
                         "description": "<the whole description, up to 4000 characters, with its line breaks>",
                         "tags": ["m17", "dm32"],
                         "contact": "<email address>", only when the user gave one
                         "terms": "2026-12-01",        the terms the user accepted
                         "app_version": "r1235 · 66ea018"}
```

A recording sent by a receiver older than 2026-12-15 has no
`krakensdr:submission`, and the note in `core:description` only when it was
recorded by the dialog itself. The recording on the receiver keeps its own
metadata: the form and the contact address are written into what is sent,
never into the user's files.

## Reading a recording elsewhere

numpy, one antenna (cu8):

```python
import numpy as np
d = np.fromfile('name_ch0.sigmf-data', np.uint8).astype(np.float32)
x = (d[0::2] - 127.5) / 127.5 + 1j * (d[1::2] - 127.5) / 127.5
```

[sigmf-python](https://github.com/sigmf/sigmf-python) (checked with 1.13):

```python
from sigmf import sigmffile
import numpy as np
c = sigmffile.fromfile('name/name.sigmf-collection')   # validates + checks the hashes
X = np.array([c.get_SigMFFile(stream_index=k).read_samples() for k in range(len(c.get_stream_names()))])
```

sigmf-python's `fromarchive()` (1.13) reads only one recording per archive -
unpack the archive first (`tar xf name.sigmf`) and open the collection as
above.

## Recordings from elsewhere

The receiver plays any SigMF recording it can map onto its pipeline (copy it
into the recordings folder, or ⬆ Upload a `.sigmf` archive):

- a folder or archive holding a `.sigmf-collection` (channels in its order,
  or by `spatial:channel_index` when every stream has one), or loose
  `.sigmf-meta` files (by name), or one `.sigmf-meta`
- `core:num_channels` > 1 (interleaved) datasets too; 1 to 8 channels in all
- complex datatypes `cu8`, `ci8`, `cu16`/`ci16`/`cu32`/`ci32` and
  `cf32`/`cf64`, `_le` or `_be` (integers scaled from their full scale - a
  `ci16` with `krakensdr:iq_scale` from that -, data far outside the
  receiver's range brought into it)
- sample rate 2.4 MHz, or 2.4 MHz divided by a whole number (interpolated)
- non-conforming datasets via `core:dataset` (a header only before the first
  sample, `core:trailing_bytes`)
- array geometry from `krakensdr:array_commands`, else from
  `spatial:element_geometry` (as custom positions, receiver frame)
