# IQ & audio recorder and playback of recordings

Moved verbatim from `kraken_doa_v2/CLAUDE.md` on 2026-10-24 (that file now keeps
only what every kraken_doa session needs, plus an index of these files). Not
loaded automatically. *Italic* topic names refer to the other files in this
folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`);
"above" / "below" meant elsewhere in the old file.

**📼 IQ & audio recorder + playback of recordings (`src/recorder.cpp`, `src/recorder_audio.cpp`, `src/sigmf.cpp`, `include/recorder*.hpp`, `include/sigmf.hpp`, `src/playback.cpp` RecSource, sidebar "📼 IQ & Audio Recorder"; format: `SIGMF.md`):**
- The user's spec (2026-10-16): record coherent IQ to disk, limited by the
  free space and the projected size; fixed lengths (10 s .. 24 h) and
  Unlimited (until the drive's reserve); OR the audio of one or more VFOs to
  WAV / compressed audio; open recordings and play them back through the
  receiver; SigMF, with the bundling of the per-antenna files chosen here.
  "Local Recording" (the DoA logger, `doa_logger.cpp`) was renamed "📝 DoA
  Recording" in the UI so the two aren't confused (commands / files
  unchanged: LOG_*, doa_recordings/)
- Bundling (decided here, SIGMF.md *Why*): a SigMF COLLECTION - one
  Recording per antenna `<name>_ch<k>.sigmf-meta/-data` + `<name>.sigmf-
  collection` (streams in channel order with each meta's SHA-512) - in the
  folder `<name>/`; transport = ONE SigMF Archive `<name>.sigmf` (POSIX tar
  of that folder, uncompressed) built ON THE FLY by the download (never a
  second copy on the disk) and the only thing an upload takes. Not
  `core:num_channels` (the spec reserves it for audio / scope channels and
  recommends collections for multi-channel IQ; per-antenna files also open
  in every single-channel SigMF tool). Array geometry + calibration bursts:
  the official `spatial` extension (v1.1.0); what the receiver needs to put
  itself back: the `krakensdr` namespace (array commands, VFO snapshot, band,
  station + GPS track, stop reason - SIGMF.md lists every field). Checked
  with sigmf-python 1.13 (venv in the job scratch): every meta validates,
  every core:sha512 + the collection's stream hashes verify, the collection
  loads all antennas; its `fromarchive()` reads one recording per archive
  (a library limit, SIGMF.md says to `tar xf` first)
- Folder: `RECORDER_DIR` (default `recordings`, cwd-relative = the Docker
  volume; gitignored, `*.sigmf` / `*.sigmf-collection` repo-wide) - a
  sub-folder per recording (IQ: the collection; audio: its files) and
  uploaded `<name>.sigmf` archives. Names `iq_YYYYMMDD_HHMMSS_<MHz>`
  (`433_920MHz`), `band_...`, `audio_...` or the page's RECORDER_NAME
  (cleaned to [A-Za-z0-9_-]); `_2`.. on a clash. ONLY recording files
  (`recording_file()`: .sigmf-meta / -data / -collection, .wav, .opus) and
  `.sigmf` archives are listed, served, packed or deleted, and a folder only
  counts when it holds such files - the folder setting can point anywhere
  (like Decoder Logging's), and before that rule a page could set it to a
  parent folder and download `doa_settings.json` / `server.key` as a "recording"
- IQ capture, two kinds (`RECORDER_IQ:full|band`; coherent, independent or
  wideband scan mode - *Independent tuners* below -, not sweep, not during
  a playback): FULL = heimdall's 8091 packets themselves (cu8 2.4
  MHz - already phase-calibrated by heimdall - 24 MB/s with 5 antennas):
  `rec::on_packet` in the data receiver thread right after the header is
  parsed (before the retune skip: a retuning packet only adds to
  `gap_pending`); BAND = one VFO's decimated block of every antenna
  (`rec::on_band_block` after the decimation barrier; ci16_le, the VFO's
  gain divided out and x8192 = `krakensdr:iq_scale` - *Band scale* below;
  at 2.4 MHz / D; D = 1 refused): while it runs the
  receiver converts every antenna and the pass is NOT fm_only (as with DoA
  on - every VFO decimates every antenna; `rec::band_vfo()`), packet loss
  before the decimation shows as a jump of `RawDataPacket::seq` (new, every
  parsed packet numbered) -> a gap. A VFO bandwidth change stops a band
  recording (SigMF has one rate per file; since 2026-12-05 also a custom
  width at the same rate - its gain differs), a channel-count change stops both.
  A reconnect to heimdall (or a switch to / from a playback) stops both
  ("the stream from heimdall was interrupted", 2026-12-22): the data
  receiver numbers its connections (`RawDataPacket::conn`,
  `PacketInfo::conn`) and the hole has no length anyone can tell, so no
  `gap_samples` could describe it. Until 2026-12-22 a drop shorter than the
  5 s no-data stop went on as one contiguous recording, the hole untold (a
  fake heimdall restarted mid-recording: 11.8 s of samples over ~15 s, no
  gap, `complete: true`, both kinds). Before its first sample a recording
  takes whatever connection it sees.
- Producer -> `IqSession` queue (chunks, channel-major, each optionally
  opening a capture segment) -> ONE writer thread (detached; it resets
  `g_iq` and signals `g_done_cv` itself - joining it from the uWS loop under
  g_mu deadlocked with its own final g_mu): per antenna `write()`, SHA-512
  (OpenSSL EVP, `sigmf::Sha512`), every 8 MB `sync_file_range` WRITE on the
  new range + WAIT on the one before + `POSIX_FADV_DONTNEED` (bounded dirty
  pages: a 24 MB/s stream otherwise piles up and stalls in bursts). A block
  is the commit unit: written to every file first, then the lengths, hashes,
  sample count and a new segment take it; a failed write cuts every file
  that took it (the failed one's part too) back with `ftruncate`, so the
  files keep one length and each hash is of its file (until 2026-12-22 an
  EIO on antenna 2 left ch0 / ch1 one block longer, ch2 half a block longer
  and ch2's hash not its file's; checked with an LD_PRELOAD write shim on
  the page-test stack). A write the system accepted can fail later, on its
  way to the drive (2026-12-22): the results of every `sync_file_range`,
  the final `fdatasync` and `close` are checked - all of them, because
  Linux reports a writeback error once per open file and the
  `sync_file_range` wait takes it, the `fdatasync` after it returns 0. Such
  a recording ends with `krakensdr:complete` false and the error in the
  stop reason and on the page. Metadata
  (all metas + the collection, tmp + rename) at the first segment, at most
  every 2 s when a segment / track point was added, final at the end with
  core:sha512 + stop reason + `krakensdr:complete`. Segments: frequency
  (exact: `coherent_tuner_hz()` - new global `requested_freq_hz` set by the
  FREQ handler, the header's float32 is ~64 Hz off near 1 GHz), a gain,
  converged <-> not, the noise flag (`spatial:calibration`), a gap
  (`core:global_index`). Nothing written = no recording (folder removed,
  "nothing was recorded")
- Limits (`disk_check_locked`, before the start): projected size = bytes/s
  x length must fit in free - reserve (reserve = max(512 MiB, 2 % of the
  drive), <= 4 GiB); Unlimited needs >= 5 s; FAT32 (`diskutil::fs_type`
  vfat): a file must stay < 4 GiB (refused for a fixed length, a stop at the
  limit otherwise). While running: free < reserve -> stop + `halt` (what is
  still queued is dropped - it would eat the reserve), a write error / the
  FAT limit -> halt, no data for 5 s -> stop. A DRIVE SLOWER THAN THE DATA
  (this Pi's SD card: 8.4 MB/s by dd, 10.1 MB/s by the speed test; full band
  needs 24): the queue may hold `mem_budget()` = 40 % of MemAvailable (64 MB
  .. 1.5 GB) and the data is written after the end ("finishing", the page
  shows the rest); with the drive's speed known (`RECORDER_SPEEDTEST`: 128
  MB incompressible + sync_file_range + fdatasync, or the out rate of an
  earlier recording whose queue passed 64 MB) a length longer than budget /
  (need - speed) is refused with the reason, and a full queue STOPS the
  recording (reason "the disk is too slow") - a coherent recording with holes
  is worth less than a shorter one. Measured on the SD card: 10 s full band =
  10.0 s recorded, written out 32 s after the start, bearings exact
- Audio (`RECORDER_MODE:audio`, every mode, also DURING a playback - the way
  to get audio out of an IQ recording): `rec::feed_audio` per recorded VFO
  in the decimation pass (the stream its FM audio / decoders get: the
  beamformer output when it ran, else the listened-to channel; in fm_only
  mode the VFO counts as `single_wanted`), queue <= 3 s per VFO; the worker
  demodulates with its own `FMDemodulatorRobust` per VFO (the live audio's
  demodulator: filters, de-emphasis, levels) at 48 kHz; demod DIGITAL = the
  decoder's voice via the new record tap (`DigitalDecoder::set_record_tap`,
  `dig::set_record_voice_handler`; the vocoder runs as for Voice to Text;
  the worker sets the tap on every recorded VFO's decoder each second, so a
  decoder switched on later is tapped too) x6 to 48 kHz, put on the VFO's
  clock (silence where there is none). Squelch on and closed = silence, or
  left out (`RECORDER_AUDIO_SKIP`). Files `<name>_D<vfo>_<MHz>.wav|.opus`:
  WAV 16-bit mono 48 / 16 / 8 kHz (msresamp) with a LIST/INFO chunk (INAM
  VFO + MHz + demod, ICMT, IART station, ICRD, ISFT), sizes rewritten every
  5 s (a crash leaves a playable file); Ogg Opus 16-96 kbit/s (RFC 7845,
  VOIP <= 24 kbit/s, Vorbis comments TITLE / KRAKEN_VFO / _MHZ / _DEMOD /
  _LAT / _LON, a page ~ every second, granule trims the padding). A file
  about to pass 4 GiB continues as `_2`. Time limit checked every worker
  loop and input refused past it (was 1 s late: 10.45 s for 10)
- Commands (`RECORDER_*` + `GET_RECORDER` in `is_query_command`; the
  control handler records the applied settings itself; refusals ->
  `{"recorder":{"notice":..}}` to every page): settings (schema, after the
  web mapper) `RECORDER_DIR / _MODE iq|audio / _IQ full|band / _DURATION 0|
  10|30|60|120|300|600|1800|3600|7200|21600|43200|86400 / _BAND_VFO -1 (the
  first VFO heard, 🔊, else the first VFO)|id / _AUDIO_FORMAT wav|opus / _AUDIO_RATE 48000|16000|8000 /
  _AUDIO_KBPS 16|24|32|64|96 / _AUDIO_SKIP / _AUDIO_VFOS all|ids /
  _LOCATION` (dir / mode / iq / band VFO / format refused while recording);
  actions `RECORDER_START / _STOP / _LIST / _DELETE:<name> / _SPEEDTEST /
  _NAME:<name> / _NOTES:<text>` (name + notes cleared after a start).
  Status `{"recorder":{settings, durations, disk{dir_abs, free, total,
  reserve, fs, mount}, mounts[], need{bps, files, rate, channels, vfo,
  max_s, ram_s (-1 = keeps up / unknown), why, mem}, speed{mbps, t, live},
  test{running, pct, error}, cur (IQ: name, iq, state recording|finishing,
  elapsed_s = recorded, written_s, limit_s, bytes, queued, budget, in_bps,
  out_bps, bps; audio: vfos[{id, file, bytes, seconds, open, sq, mhz,
  demod}], dropped_s), last{kind, name, reason, error, bytes, seconds, t},
  error}}` on a change, every second while recording, every 3 s idle (the
  need follows the VFOs / mode / drive); list `{"recordings":{dir, dir_abs,
  items[{name, kind iq|audio, form folder|archive, bytes, mtime, writing,
  channels, rate, datatype, seconds, freq_hz, start, format, description |
  files[{name, bytes, seconds}] | error}]}}` on a change (1 Hz timer
  `rec::tick_messages`)
- HTTP (websocket_server.cpp, host check + token as /recordings):
  `GET /recording/<name>` (an IQ folder -> `<name>.sigmf`, an audio folder
  -> `<name>.tar`, an archive as it is; `rec::download` returns the parts -
  tar headers + file ranges - and `stream_parts` pumps them with tryEnd /
  onWritable; 409 while it is being recorded), `GET /recording/<name>/<file>`,
  `POST /recording_upload/<name>.sigmf` (Content-Length checked against free
  - reserve and FAT32; `rec::Upload` = its own writer thread, the socket
  `pause()`d above 16 MB queued and resumed via loop->defer below 4 MB; at
  the end fdatasync + `sigmf::open_recording` on the part file, else 422 and
  it is deleted; uploads to the SD card ran at its 10.7 MB/s)
- Playback (`playback.cpp`, the debug playback's machinery - sandbox,
  refusals, heimdall disconnected, nothing outward - with a second source):
  `PLAYBACK_OPEN:<name>[:<its VFOs 0|1>[:<loop 0|1>]]`, `PLAYBACK_PAUSE:0|1`,
  `PLAYBACK_SEEK:<s>` (applied by the receiver thread, packet-aligned),
  `PLAYBACK_LOOP:0|1`; refused while an IQ recording runs (and an IQ
  recording during any playback). `RecSource`: `sigmf::open_recording`
  (folder / archive / collection / meta; tar members found by `tar_index` -
  ustar + pax + GNU long names / base-256 sizes), every data file mmapped
  once; cu8 at 2.4 MHz copied as bytes (`fast`), anything else converted
  (`raw()`: every complex u/i 8-32 and f32/f64, le / be, iq_scale, foreign
  data > 0.95 or < 0.02 full scale brought to 0.5), interpolated x L like the
  test transmissions (`design_interp`, shared now) and put back at the VFO's
  offset (`krakensdr:band`, a double-precision phasor), + 0.6 LSB of dither.
  Header per packet from the capture segments: frequency (minus the band
  offset), per-antenna gain, phase state, noise flag = calibration (so the
  DoA holds as it did live), the change counter on a frequency change;
  `requested_freq_hz` follows (exact frequency). Session
  (`apply_rec_session`, 1.2 s after the start): coherent, the recording's
  `krakensdr:vfos` when asked, else the user's DECIMATORS again (every
  decoder was switched off first to drop the talkers), its
  `krakensdr:array_commands` (whitelisted prefixes), else its
  `spatial:element_geometry` as CUSTOM_POSITIONS, DOA:1 with >= 2 antennas,
  the station: `StationInfo::setPlaybackOverride` (new; resolve() returns it
  - a static one, or moving along `krakensdr:track` reported as a GPS fix
  with speed so mobile DF runs), cleared at Stop. Status `{"playback":
  {kind "rec"|"test", rec{name, channels, rate, datatype, format, dur_s,
  pos_s, paused, loop, ended, t_ms, start_ms, station, moving, vfos,
  description}}}`; the page interpolates the position between pushes
- UI (kraken_doa.html "📼 RECORDER" block + "📼 IQ & Audio Recorder" box
  after DoA Recording; element ids `iqr-*` - `rec-list` collided with the
  DoA Recording list, which then showed the IQ recordings; JS `rec*`): IQ /
  Audio switch, full band / VFO band (+ VFO), audio VFO ticks (All), format,
  leave out silence, lengths with their sizes (`doesn't fit` / `drive too
  slow` disabled; Unlimited says how long), name, notes, station position,
  the need line, Start / Stop, the running recording (progress, memory
  buffer, per-VFO open / closed / no squelch), the last result, Drive (drive
  list, folder, free bar, reserve, FAT32 note, ⏱ Test write speed), the list
  (📡 / 📦 / 🔊; ▶ Open, ⬇ download - streamed into a file with the File
  System Access API where the browser has it, else via a blob after asking
  above 1.5 GB ("Download into memory", the page's own dialog with the
  receiver's path to copy from) -, audio ▶ listen / ⬇ per file, 🗑 ("Delete
  recording", Delete - `uiConfirm`, *sidebar.md* "Dialogs")), ⬆ Upload (XHR progress,
  free-space check first), "Open with its VFOs"; the playback's
  transport (position slider, pause, loop, recorded-at time, stop) at the
  top of the box; body class `pb-rec`: the banner / overlay "📼 PLAYBACK - not
  live" in purple with the name + position
- Antennas (2026-12-02, the user's request: "record the coherent IQ of all
  5 antennas, 2-4 of them, or just one - and choose which, e.g. antenna 0 and
  antenna 4", for the Recorder and Send IQ alike):
  - **The setting** `RECORDER_ANTENNAS:all|0,4` (persisted
    `recorder_antennas`, default `all`; `parse_ants`: numbers below
    MAX_CHANNELS, sorted, duplicates dropped; refused while recording).
  - **The session:** `IqSession::ants` (file k = antenna `ants[k]`, `M` =
    files) and `M_array` (the packets carry every antenna: `on_packet` /
    `on_band_block` compare the channel count with it and copy antenna
    `ants[k]`).
  - **Names and metadata:** `_ch<antenna>`; `spatial:channel_index` = the
    antenna, `spatial:num_elements` = `M_array`. The collection gets the
    antennas' streams and geometry points, `krakensdr:antennas`,
    `krakensdr:array_elements`, and NO `krakensdr:array_commands` when not all
    are recorded: playback then uses the points as a custom array
    (*SIGMF.md*).
  - **Refusals:** an antenna the array doesn't have (fewer antennas since)
    makes `need.why` "antenna 5 is not in use (5 antennas: 0-4)", and Start
    is refused with it.
  - **The upload log** (*send-iq.md*): the list's IQ items carry `uploads`
    from `.krakenrf_uploads.json` in the folder (`rec::note_upload`; a
    delete drops the entries).
  - **Status:** `need` and `cur` carry `ants` and `array` (the page:
    "Antennas 0, 4 of 5"). The list's items carry `antennas` (their
    streams' channel indexes; the page: "ant 0, 4").
  - **Page:** the IQ options' **Antennas** row: All, then one button per
    antenna of the array. From All, a number picks just that antenna (the
    user's correction, 2026-12-02: it used to pick all but that one); after
    that, taps add and remove antennas. Taps build on the last choice sent until
    the broadcast shows it (`recAntsSent`; quick taps lost changes before).
    The last antenna can't be untapped.
  - **For *send-iq.md*:** `rec::start_iq_antennas(ants, seconds, notes,
    &name)` (a full-band recording of those antennas, location off, the
    user's settings untouched), `rec::stop_iq(name)`, `rec::last_info()`.
- **Band scale** (2026-12-05; a VFO-band recording sent through Send IQ -
  24 kHz, gain 49.6 dB - had 99 % of its samples at +-32767 during the
  transmission and 33 % of its noise samples without one):
  - **The defect:** `on_band_block` wrote the VFO's decimated sample x16384
    as if 1.0 were the tuner's full scale, but the decimator has a passband
    gain G = 2.4 MHz / bandwidth (each stage 1 / (2 cutoff), *vfo-bandwidth.md*:
    x100 at 24 kHz, x2400 at 1 kHz). Anything above 2 / G of full scale
    clipped (24 kHz: -34 dBFS; noise of 26 LSB rms per I / Q). The playback
    reads `value / iq_scale` and interpolates with unity gain, so such files
    also played G louder than received (measured +18 .. +66 dB, held near
    +1.8 dBFS by the clipping of the 8-bit re-quantisation).
  - **The decimator's gain, measured** (job scratch `gain_check.cpp`, the
    real `SharedDecimator`, 19 widths 1 kHz - 1.5 MHz): G = the product of
    each stage's tap sum (`planStages`) = 2.4 MHz / bw within 0.4 % (worst
    -0.39 % at 1920 Hz over 3538 widths - the review's scan; 13 kHz, a custom
    width: 185.09 vs 184.62; efficient widths within 0.1 %); a tone
    through the decimator within 0.08 % of G; the passband's peak <= 1.003 G.
    A saturated tone (I, Q = +-full scale) gives 1.27 - 1.30 x full scale up
    to 50 kHz and 1.66 - 1.84 from 100 kHz (harmonics in the band); the bound
    for ANY input with |I|, |Q| <= 1 (sqrt 2 x the L1 norm of the whole
    cascade / G) is 2.24 - 2.52. The worst input built for it (`adv_check.cpp`:
    every sample a corner of the 8 bits, 0 / 255, each in phase with its tap
    of the cascade and the mixer at one output sample) reaches 2.00 - 2.30
    with the VFO off the tuner's centre (1.58 - 1.78 on it).
  - **The fix:** each sample x `BAND_SCALE` / G, G = `vfo_gain_for(width)`
    (the plan's, at the start); `BAND_SCALE` 8192, so the bound is 20.6k
    counts. Metadata per stream: `krakensdr:iq_scale` 8192 (= the tuner's
    full scale), `krakensdr:vfo_gain` G - the KEY marks the new meaning
    (`sigmf::Stream::has_vfo_gain`; its value, `Stream::vfo_gain`, is 0 when
    unusable: not a number, NaN, < 0.5 or > 2400) - and
    `krakensdr:bandwidth_hz` (the krakensdr extension 1.1.0). The collection
    keeps `krakensdr:band` `bandwidth_hz`; Send IQ's `prepare()` now writes it
    into the collection it makes too (a one-antenna archive has none: the
    stream's key carries the width).
  - **The block's width:** the session's width, rate and G are the
    decimator's at the start. `on_band_block` gets each block's own width
    (`result.decimated_data.bandwidth_hz`, the width the block was filtered
    to; data_receiver.cpp's one call) and compares it - no `getDecimator()`
    per block (that took the decimator mutex, a search and a shared_ptr copy
    each ~7 ms block: cheap, but it compared the LIVE width, so a block
    decimated before a change could pass). A block of another width or rate
    stops the recording ("the VFO's bandwidth changed"), the first one too
    - so every sample of a file is at its G. At the start: a block
    decimated before a width change just ahead of RECORDER_START can't reach
    the recorder - the data thread reads `band_vfo()` (-1 until the session
    is published) before it reads the VFO's width, and both commands run in
    order on the uWS loop (measured with a test hook holding every band
    block 60 ms: no such block in 30 starts). A skip of such blocks before
    the first sample was tried (452556bc) and reverted (961a2614): it
    guarded nothing, and START + a width change in one burst then skipped
    every block and ended after 5 s as "no data from the VFO". A file
    started right after a width change can begin with the decimator's own
    start-up transient (its filters restart: the first ~7 ms ~1.2 dB low)
    - the decimator's, not the recorder's.
  - **Why 8192, not 16384:** at 16384 the built worst input clips (37.6k
    counts) - 8192 holds it (18.8k) and the bound (20.6k). Random realistic
    scenes (`rand_check.cpp`, 2500 at 16384 and 800 at 8192: noise 0.5 - 40
    LSB, 0 - 3 tones -80 .. +6 dBFS, hard-limited bands of noise, any width
    and offset, all through the 8 bits' clipping) peaked at 1.94 x full
    scale: 31.8k counts at 16384, 0.3 dB from the cap.
    What 8192 costs: the 16 bits' rounding next to the tuner's own noise in
    a narrow band (`round_dump.cpp` + `round_check.py`: analog Gaussian noise
    of sigma LSB, the 8 bits' quantisation and clipping, the real decimator,
    the noise power within +-0.4 bw rounded vs not; reproduces the review's
    `rev_check` to 0.04 dB): +0.57 dB at 1 kHz over 0.5 LSB (an RTL-SDR's
    quietest floor; +0.77 dB at 0.25 LSB, +0.19 at 1 LSB, +0.05 at 2 LSB),
    +0.30 dB at 2 kHz, <= 0.17 dB from 5 kHz, <= 0.06 dB from 12.5 kHz - a
    weak signal at 1 kHz loses up to ~0.6 dB of SNR (an earlier estimate
    here, 0.46 dB, was too good). 12288 was considered: 2.25 x less rounding
    noise (+0.27 dB at 1 kHz / 0.5 LSB), but the bound is 2.50 x 12288 =
    30.7k counts - no margin left for a plan change; rejected. No dither: the
    tuner's noise already dithers the 16 bits.
  - **Old files** (2026-12-05, the orchestrator's change of requirement -
    they had always played G louder than received, +18 .. +66 dB,
    saturating the 8 bits): an old file is `krakensdr:format` band, ci16,
    `iq_scale` 16384 and NO `krakensdr:vfo_gain` key in the first stream -
    not the extension's version (Send IQ writes 1.1.0 into an old file's new
    collection), not "vfo_gain unusable" (a new file with a malformed value
    is not divided again). The playback divides G out
    (`rec::vfo_gain_for`, the recorder's own function, in recorder.hpp;
    clamped to 1 .. 2400), the width from the metadata by
    `sigmf::band_width_hz`, each through `clamp_bandwidth_hz`, first found:
    the collection's `krakensdr:band` `bandwidth_hz` ("band"), the stream's
    `krakensdr:bandwidth_hz` ("meta"; new files), the recorder's "VFO D<n>
    band <x> kHz" in `core:description` ("description"; what an old Send IQ
    archive carries: one antenna has no collection, several one without the
    width), else 2.4 MHz / rate ("rate"). A known width is never replaced by
    the rate's, the `krakensdr:vfos` snapshot never used, nothing
    auto-ranged from the samples. `width_err.cpp`: the description is within
    0.43 dB below 5 kHz, 0.08 dB above, exact for whole kHz; 2.4 MHz / rate
    is exact for a width that fills its rate, else plays loud by up to +1.6
    dB below 25 kHz (+1.25 at 13 kHz), +1.9 below 100 kHz, +2.5 below 600
    kHz, +3.5 to 1.2 MHz and +6.0 dB at 1.2 - 2.4 MHz (2.4 MS/s). Clipped
    samples stay clipped, now at 2 / G of full scale. The status carries
    `vfo_gain_divided` / `vfo_gain_from`. List, Send IQ and hashes are
    unchanged; foreign and full-band files are read as before.
  - **Who reads or writes band recordings:** the recorder (`on_band_block`,
    `meta_json`; the collection keeps `krakensdr:band`), Send IQ
    (`rec::start_iq_antennas` - the same path - and `prepare()`, which
    re-serialises each stream's metadata: `iq_scale` / `vfo_gain` /
    `bandwidth_hz` go along, and writes a new collection with
    `krakensdr:band` `bandwidth_hz`),
    playback (`RecSource`: `value / iq_scale`, / G for an old band), the upload
    (`sigmf::open_recording`). The plugin SDK's offline reader and
    `make_testsignal.py` read no SigMF; the AI assistant's `capture_iq`
    (`ai_capture.cpp`) has its own decimator with unity-gain taps and
    writes cf32 - not affected.
  - **Playback limits** (the reader, unchanged): a band peaking above the
    tuner's full scale (a saturated tuner) clips in the playback's 8-bit
    stream - a saturated tone plays 1.0 - 1.2 dB under live, the file holds
    it whole. The playback's 0.6 LSB dither adds to the band's noise: +0.45
    dB over a 2 LSB tuner floor (measured mean of 8 widths +0.44). The VFO's
    `lvl` reading (band power over the floor) reads a weak tone in a wide
    band up to 2 dB high in playback - the floor comes from the silent
    spectrum outside the band; the peak bin agrees.
  - **Tests:** see the end of this file.
- Shared: `include/utils/disk_util.hpp` (mkdirs, absolute, disk_space,
  fs_type, mounts_json - moved out of decoder_log.cpp, which uses it now)
- Tests (job scratch 46eef211, not in the repo; a TEST build on 5708x +
  fake_heimdall.py - 5-antenna UCA scene, CW at +100 kHz from 60 deg, FM
  tone at -300 kHz from 200 deg, calibration bursts, logged control port -,
  fake_gpsd.py, wsc.py, cdp.py headless Chromium): t1-t8 + t_ui (21 checks):
  full band 10 s -> 240 MB, 1 capture, hashes, bearings 60.0 / 200.0 from the
  recorded bytes (sigcheck.py, independent); live DoA 60 / 200 = playback 60
  / 200; VFO-band playback 200 on its VFO; pause / seek / loop off -> ended;
  refusals (FREQ, IQ during playback, a day of full band, traversal 404,
  folder-parent downloads 404); settings file byte-identical after Stop;
  audio WAV 16 kHz + Opus 24 / 32: the FM VFO a 1000 Hz tone, durations
  10.0 s, ffprobe tags; download tar = the folder byte for byte; upload ->
  archive playback 60 / 200; junk upload 422 + cleaned; SD card (RAM buffer,
  speed test, 60 s refused); unlimited band + Stop; retune during a band
  recording -> segments 433.70 MHz + calibration; bandwidth change stops;
  GPS track 29 points -> playback moves the station, rdf "gps" 15 m/s;
  shutdown mid-recording -> final metadata "kraken_doa shut down"; foreign
  sigmf-python recordings (3-antenna ci16 collection with spatial geometry
  only -> 130.0 deg; 1-channel cf32 at 240 kHz interpolated); debug playback
  regression (ais-four-ships 4/4 within 0.1 deg)
- Band scale tests (2026-12-05, job scratch 5422ca20 `w_rec`, not in the
  repo; TEST builds on 288xx of the unmodified tree and the fix, a
  fake_heimdall scene per case - 5-antenna UCA, the tone from 60 deg, its
  truth measured from antenna 0's own bytes):
  - Offline, the real `SharedDecimator`: `gain_check` (G per width, above),
    `adv_check` (the built worst input: 2.30 x; clips at 16384, 18.8k counts
    at 8192), `rand_check` (2500 at 16384 + 800 at 8192 random scenes: none
    at the cap, a lone tone at the scale x its fraction within 0.04 dB in
    all 314 checked).
  - Live, 8 widths 1 kHz - 1.2 MHz x tones -60 .. 0 dBFS over 2 LSB, a
    saturated tone, a hard-limited band, -60 dBFS over 0.5 LSB, noise 2 / 26
    LSB, the 24 kHz submission's scene (an FM carrier past full scale over
    26 LSB): before - 1 kHz -60 dBFS 35 % of the samples at +-32767, 24 kHz
    -20 dBFS 87 %, the submission's scene 98.9 %, playback +18 .. +66 dB;
    after - 0 samples at the cap in all 81, every tone 8192 x its fraction
    within 0.01 dB, the band's power the bytes' within 0.03 dB; playback
    (the peak bin, mean over the window) within 0.5 dB of live for every
    tone but one at -60 dBFS (+0.57; its bin ~9 dB over the noise), noise
    as live + the dither within the meter's own scatter (live vs live sd
    0.65 dB); DoA = live wherever live found the source. 20 random cases
    (width, offset, level, bearing, noise): the same.
  - Old files (made by the unmodified build, played on both): the same
    level (3 plays each: within 0.05 dB lvl, 0.11 dB peak bin - the meter's
    spread), DoA, list items, hashes. New files on the unmodified build:
    the live level (it reads `iq_scale` the same way).
  - Send IQ (a fake service on 127.0.0.1, `KRAKEN_SUBMIT_URL`): the 24 kHz
    band of antennas 0 + 4, a -30 dBFS tone: before 810k samples at the cap
    per antenna (45 %), after none, the tone within 0.01 dB, `vfo_gain`
    sent. Antennas 1 / 2 / 5, a retune (segments), 24 -> 50 kHz and 13 ->
    14 kHz (same rate) stop it, SHA-512 of every file.
  - Mutants caught: no gain divided (clips, +34 dB), D for G (+1.26 dB at
    13 kHz), `iq_scale` 16384 written over 8192 counts (-6 dB, headroom),
    BAND_SCALE 16384 (headroom: 37.6k counts), the same-rate stop removed.
  - Old files at playback and the review (same scratch, builds of 452556bc - its playback and metadata are the final ones;
    `compat2.sh`, `craft.py`, `suite_race.py`, `round_check.py`,
    `width_err.cpp`): old recordings made by the unmodified build,
    unclipped (each width's tone at 0.8 / G of full scale), at 1 / 5 /
    12.5 / 13 / 24 / 100 / 300 kHz / 1.2 MHz play within 0.05 dB of live
    (peak bin, 3 plays) and the same DoA (60.0), the gain from the
    collection's width; at 1 kHz (a -69 dBFS tone near the playback's
    dither floor, plays scattering -75.0 .. -75.8 dBFS) +0.23 / +0.59 dB in
    two runs. The list items and every SHA-512 identical on both builds.
    The user's 24 kHz Send IQ archive (a copy): one antenna, no collection,
    gain 99.97 from its description, plays at -43.5 dBFS peak bin (the
    unmodified build: -9.5, saturated); what clipped stays clipped. Crafted
    copies: one antenna of the 13 kHz file as Send IQ packs it (width from
    the description: fixed = unmodified - 20 log10 G within 0.01 dB; the
    rate's width would be +1.25 dB), a malformed collection width (-> the
    description), no width (-> the rate, 24 kHz fills it: exact), new files
    with `vfo_gain` "x" / 1e30 / the key removed (iq_scale 8192: nothing
    divided), an old file with `vfo_gain` "x" (the key there: nothing
    divided). New files (R2 subset, 16) and the recorder suite (51, with the
    width keys in meta / collection / Send IQ's collection and a same-rate
    width change sent with RECORDER_START, 6x) unchanged.
  - Mutants caught (each against the fixed build's plays / its own test):
    the old file's gain not divided (+40 .. +67 dB), "vfo_gain usable" for
    "the key present" (the old file with a malformed value divided: -40
    dB), any `iq_scale` for 16384 (a new file without the key: -40 dB), the
    description skipped (the rate's width: +1.3 dB), the block's width not
    compared (a 13 -> 14 kHz change goes on; at the start: 8 s written at
    the other width's gain, 0.7 - 1.8 dB off).
  - The start (961a2614; `suite_race.py`, `start_judge.py`): a same-rate
    width change sent just before RECORDER_START (6x): the file runs to
    Stop at the new width, every 102-sample block within 0.11 dB but the
    decimator's own first-block transient; with a test hook holding each
    band block 60 ms (never committed) 30 starts brought no block of the
    old width. START then the width at once (4x): stopped at once, "nothing
    was recorded (the VFO's bandwidth changed)" - the skipping variant
    (452556bc) instead waited 5 s for "no data from the VFO". The final
    build: the recorder suite 51 / 51, the R2 subset 16 / 16.
  - The 1 kHz old file's +0.23 / +0.59 dB is the playback's at that scene
    (a -69 dBFS tone over 0.5 LSB, near the dither floor), not the old-file
    rule: a NEW 1 kHz file of the same scene plays +0.14 / +0.72 / +0.52 dB
    over its live level.
- **Independent tuners** (2026-12-19; Carl: "the IQ recording feature does
  not function in INDEPENDENT mode"): IQ was refused outside coherent mode
  since the recorder's first commit (`need_for`: `multi_tuner_mode()` ->
  "IQ recording needs coherent mode"; the page had its own copy of the
  rule), so generic RTL-SDRs - independent mode only - could never record
  IQ. Now (SIGMF.md *Independent tuners*):
  - `need_for` takes `operating_mode_index()`: sweep refuses ("the tuners
    hop"); independent / wideband scan record the tuners chosen
    (`RECORDER_ANTENNAS`, the page says "Tuners"), a VFO band records the
    VFO's own `tuner_channel` only (`need.tuner`, one file; the antenna
    choice is hidden). `IqSession::opmode` / `tuner` fixed at the start;
    no array commands, no geometry, `krakensdr:mode` in every meta and the
    collection (krakensdr extension 1.2.0), "tuner" wording in
    description / hw / the log line / status (`need.mode`, `cur.mode`) /
    list items (`mode`).
  - `on_packet`: each file's frequency is its tuner's -
    `indep_tuner_freq_hz[a]` when the header agrees within 500 Hz
    (independent), the header's float32 (wideband scan), the array's
    centre (coherent, as before). `PacketInfo::mode` = the header's
    mode flags (`hmode`): a mismatch before the first sample waits (the
    client's switch still on its way to heimdall), after it stops the
    recording "the operating mode changed" - also a coherent recording
    when the mode leaves coherent (it went on recording the tuners as an
    array before). `on_band_block` gets the VFO's tuner (-1 coherent;
    `data_receiver` now runs the band tap in every mode and labels the
    block with `exact_tuner_hz(tuner)` + offset); a VFO moved to another
    tuner or a mode change stops it.
  - Playback (`RecSource::indep` from `krakensdr:mode`): each channel's
    header frequency from its own stream's capture, `indep_tuner_freq_hz`
    set from them (exact), phase field | 0x800, the session runs
    `OPERATING_MODE:independent` (no array settings, no DOA:1);
    `refuse()` allows only the recording's mode. Refused on the Wideband
    (downconverter) variant (coherent only there). Stopping replays the
    user's settings as before (mode and TUNERS come back).
  - Playback stop on generic RTL-SDRs (found by this test, older than
    it - any playback did it): the playback's packets clear
    `server_generic_rtlsdr`, and `stop()`'s settings replay ran before
    heimdall's first packet, so the saved coherent mode was accepted; the
    client then followed heimdall back to independent with the tuners
    from a stale header (the user's 440 MHz came back as 100 MHz).
    `enter_sandbox` keeps the flag, `stop()` puts it back before the
    replay (the coherent mode is refused quietly, as at every start).
  - Not changed: segments are shared by all files (a retune of one tuner
    starts a segment in every file, the others' frequency unchanged);
    heimdall flags no retune of one tuner, so its settling (a few ms)
    stays in the recording.
  - Tested (job 389e4502 scratch, not committed): the real heimdall on the
    fake librtlsdr rig (scene_basic: CW 430.25 / 434.5 / 438.8 MHz) + a
    port-moved kraken_doa, `e2e.py` 35 checks (+ `generic.py` 8: one
    generic dongle records, plays back, and Stop returns its tuning): coherent baseline (5 files
    at 433 MHz, array commands, hashes); independent tuners 0-2 at 430.5 /
    434.0 / 438.5 MHz: three files at exactly those frequencies, each
    file's spectrum holds its own tuner's CW at the right offset (42-58 dB)
    and not a neighbour's (< 3 dB); a retune of tuner 1 mid-recording: one
    contiguous recording, a second segment at the same sample in every
    file, only ch1 433.5 MHz; VFO band on tuner 1 at +500 kHz: one file
    `_ch1`, 434.5 MHz, 240 kHz, the CW at DC (63 dB); a mode change stops
    it with no coherent packet in it; sweep refused; playback of the
    independent recording runs independent mode with the recorded tuners,
    the Mode switch refused, Stop returns the user's tuners; a coherent
    recording still plays coherent from independent mode. Page (headless
    Chromium, clicks): label "Tuners", Start enabled, tuners 0 and 2
    picked and recorded ("Tuners 0, 2 of 5"), the list says "independent
    · tuners 0, 2", a band hides the picker, coherent says "Antennas"
    again; no console errors.
