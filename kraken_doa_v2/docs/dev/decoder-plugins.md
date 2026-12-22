# Decoder plugins

Moved verbatim from `kraken_doa_v2/CLAUDE.md` on 2026-10-24 (that file now keeps
only what every kraken_doa session needs, plus an index of these files). Not
loaded automatically. *Italic* topic names refer to the other files in this
folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`);
"above" / "below" meant elsewhere in the old file.

**Decoder plugins (`plugins/`, `src/digital/dig_plugin.cpp`):**
- A plugin is a folder `plugins/<id>/` (`[a-z0-9_-]{1,32}`, not `sdk` /
  `lib`): decoder.cpp with `KRAKEN_PLUGIN(Class, {.id, .name, .description,
  .version, .sample_rate, .min_vfo_rate, .author, .auto_detect, .options})`
  (fields in that order; `.auto_detect` is ignored), optional extra .cpp/.hpp, README.md. API
  `plugins/sdk/kraken_plugin.hpp` (`kp::Decoder::process(const kp::cf*, n)`
  gets the VFO's complex baseband at `sample_rate`; `kp::Host`: fact / event /
  valid / audio (8 kHz) + audio_channel (whose talker channel - Voice to
  Text) / voice_state / freq_error / verbose / voice_wanted /
  time / log, calibrating (heimdall's noise-source bursts / the retune
  hold: wire CAL 11, see *GNSS*), map_point / table_* / message / raw (data log) / talker +
  talker_end (DoA per radio, see *DoA per talker*) / station / tune
  (retune request, `Info::tunes` plugins only - see *LTE / 5G NR Cell
  Decoder*) / table_detail (a table row's label / value lines) / rf_hz +
  rf_inverted (the RF at the input's 0 Hz: wire RF 7 "rf_hz" = the
  engine's `rf_hz_` + `afc_hz_`; rf_inverted is always false since the
  Invert option went, 2026-11-19 - an older host sent "rf_hz,inv"), sent by
  `send_settings` when it moves > 10 Hz and after a (re)start; offline
  `--rf HZ` or the sidecar's `rf_hz`) / option_choices (an option's list
  known only at run time - dab's programmes - as value / label pairs, wire
  OPTION_CHOICES 42; *Digital decoders* has the host side; the offline test
  prints the final lists) / option_state (2026-12-18: what an option's control
  shows now - `kp::OptionState` state "" / "inactive" / "hidden", badge <= 12
  bytes, note <= 160 bytes, both through `kp::wire::clean_text`; wire
  OPTION_STATE 51 = key, state, badge, note '\0'-separated, later fields
  ignored; `kp::wire::option_state_clean` is the one rule of both ends; only a
  declared non-secret key that is no `kp::wire::HOST_OPTIONS` key - the SDK checks `kp_plugin_info()`, kraken_doa the
  runner's `PluginInfo`; `WireHost` sends a state only when it differs from
  the last one sent for the key and forgets them at a RESET (its first call
  after one is sent again: with a host that keeps them a repeat, with commit
  b3fad8f9's host, which cleared at a RESET, the refill);
  `Engine::on_option_state` -> `Report::opt_state_set` ("<plugin>.<key>",
  all empty = removed), cleared per plugin where option_choices' lists are
  (process start / stop / crash, `rebuild_runners`), all of them in
  `DigitalDecoder::set_mode`, but NOT in `reset_all` (the RESET of a retune:
  2026-12-18, wiping them there blanked the chips and flashed GNSS's
  Channels list at every retune until the plugin's next pass) nor by `clear_all`
  (DIGITAL_CLEAR clears the log; the plugin wouldn't send an unchanged state
  again); the status JSON's `"opt_state":{"gnss.glo":{"state":"inactive",
  "note":".."},..}` beside `"choices"`, empty fields and all-empty entries
  left out, `{}` = none; the offline host prints each change and a dropped
  key with `--verbose` only - a plain run's output is unchanged) / keep_stream + stream_reach_s (a longer stream
  for the plugin's packets, up to 30 s: wire STREAM_KEEP 50 ->
  `DigitalDecoder::deliver_keep` -> `TalkerDoa::keep_stream`, answered by the
  OPTION `stream_kept=S` - a host-only key in `kp::wire::HOST_OPTIONS`;
  withdrawn when the process ends; the grant rule `kp::stream_grant` is
  shared with the offline host, which also drops packets older than its
  stream less the receiver's lead (1.75 s) and the channel filter's run-in;
  a plugin that never asks keeps exactly its old behaviour; doa-per-talker.md *Late packets*) / gaps
  (2026-12-16; `Info::gaps`, `--info` `"gaps":true` only when set, `PluginInfo::gaps`;
  `Decoder::gap(n)`: wire GAP 12, uint64 samples per antenna at the plugin's rate, sent by
  `Engine::send_gap` before the next SAMPLES / SAMPLES_MC chunk the pipe takes - the chunks
  it refused (`Runner::gap_pending`, the same count as `dropped`) and, for such a plugin
  only, what is KNOWN lost before a block (`Block::lost` / `lost_pos`, samples of the VFO's
  stream, converted to the plugin's rate in `Engine::run`, the fraction carried in
  `Runner::lost_frac`; added to `dropped` too): the blocks `DigitalDecoder::enqueue` dropped
  (a VFO block's own samples for the VFO's plugins, its span for the internal streams'), and
  `DigitalDecoder::note_lost` from the decimation thread; cleared by RESET and a new process.
  Until 2026-12-17 it was a jump of the block positions (`Runner::pos_next`: "a block at pos
  holds the ny samples from pos") - false for a beamformed VFO in FD-DAS (whole 128-sample
  hops, none until 256, held back and caught up: a false W_GAP on most blocks, `dropped`
  growing without limit) and steady 1-sample false gaps for a resampler at a non-integer
  ratio. The offline host's `--gaps` cuts its input the same way; kraken_doa's own raw-packet
  drops - `RawDataBuffer` full / stale (handed back by `try_pop_packet` under the queue's
  lock: a drop after the pop belongs after the packet), the decimation thread's > 1500 ms
  stale - count their samples per channel and every active VFO's `stream_pos` advances over
  what they would have given (`DecimatorInstance::advance_over_lost`, the remainder kept per
  VFO; the advance also goes to the VFO's decoder, `note_lost`) - a B1I run's 262 "Dropped
  (full)" packets reached no plugin before; positions then are the input's, and talker DoA /
  MUSIC frame positions / pos_map start over at the jump as at a queue drop; a loss while
  nothing is decimated is forgotten (no position moves then); retune skips aren't drops; heimdall's
  8091 drops are told since 2026-12-16: the header's `phase_state` bits 16-31 = whole sets
  missing before the packet (its L2-raw cap, a flush, a slow connection; a lower bound across
  an L1 flush; ignored on a connection's first packet - a hole from before it), read in
  `data_receiver.cpp` before the mask - `told x samples` rides on the
  next packet queued (`RawDataPacket::upstream_lost`, carried past a skipped retuning packet)
  and is added to `lost_raw` first, also when kraken_doa then drops that packet itself
  (`drop_front` adds it, the stale path adds it) - so it is counted once; `packet_seq` skips
  the told sets (the VFO-band recorder's gap, bin_doa's contiguity), the full-band recorder
  notes a gap (`PacketInfo::lost`), the AI assistant's capture counts a gap (`aicap::on_packet`
  `lost_sets`: calibration_gaps / skipped_packets), the Signal ID snapshot restarts (`stream_gap`); counted
  apart as "dropH" / "Dropped upstream (heimdall)" with a stderr line every 10 s at most;
  ignored in sweep mode (every hop's flush is a told hole there). Checked on the fake-librtlsdr
  rig with heimdall's conversion stalled: the gnss plugin's `dropped` 35.6 M samples in 67 s
  against 15 k (pipe refusals only) with the previous kraken_doa) / trunked systems, for trunk following
  (2026-11-20; `Info::trunking`, `--info` "trunking", `list_json`
  "trunking"): trunk_system (`kp::TrunkSystem` key / name / site / control,
  wire TRUNK_SYSTEM 43), trunk_channel / control_channel / grant_end
  (`kp::TrunkChannel` name / number / freq_hz = downlink / slot /
  uplink_hz, wire 44 / 45 / 47: name, number, freq_hz, slot, uplink_hz),
  grant (`kp::Grant`, wire GRANT 46: E fixed fields - 12: name .. bw_hz,
  uplink_hz - then option pairs, the PLOT_EX pattern), call (`kp::Call`
  ACTIVE / ENDED / RELEASED on a traffic channel, wire CALL 48); limits
  `kp::wire::TRUNK_*`, enforced by the SDK and again by `Engine::on_trunk`
  (digital_decoder.cpp), which hands them, the lead plugin's only, as
  `trunk::PluginEvent` (`include/digital/trunk_event.hpp`) to
  `DigitalDecoder::set_trunk_handler` -> `trunk::on_plugin_event`
  (`trunk_follow.cpp`, wired in `DecimatorManager::ensureDigital`), plus a
  RESET of its own after a VFO's reports went stale (`reset_all`,
  `stop_all`, a plugin restarted / rebuilt / crashed, Auto detect's lead
  changed; only after at least one report). Reports still in the pipe from
  before a retune are dropped, as all output is (*Stale output* below). The
  offline test prints
  `(system)` / `(channel)` / `(control)` / `(grant)` / `(grant end)` /
  `(call)` lines (a line equal to the last one printed for the same
  system / channel / grant / call - an unchanged state - is quiet; every
  change prints, a change back too) and `trunk ...` summary lines;
  `tools/digi_test.cpp` prints what the engine delivers (`[trunk] ...`,
  `--retune S:HZ`, `--stop S`); `sdk/tools/wide_scene.py` places
  narrowband files anywhere in the 2.4 MHz for wide playback entries
  (`plugins/SDK.md` *Trunked systems*); `kp::Option` key/label/default/choices "v=Label|..."/help/hidden
  - hidden: no control in the panel, set by a table row click; dab's Programme),
  helpers `plugins/sdk/kraken_dsp.hpp`, the shared library `plugins/lib/`,
  guide `plugins/SDK.md` (written for LLMs too)
- `plugins/Makefile` builds `lib/build/libkrakendig.a`, compiles each
  plugin `.cpp` to its own object (`plugins/<id>/build/obj/<name>.o`: make
  -j spreads a big plugin over the cores, an edit recompiles one file; a
  header, `CXXFLAGS` or `LICENSE` change recompiles the plugin's objects - no
  compiler-written `.d` files, as the AI assistant may write plugin folders),
  then links them + `sdk/plugin_host.cpp` + the library into its OWN
  executable `plugins/<id>/build/decoder` (linked as decoder.tmp, then
  renamed: a running copy keeps its inode). The top Makefile's `plugins`
  target runs it with -k and only warns on failure; CMake has an ALL target.
  Every plugin and libkrakendig build with `-O3 -fno-math-errno
  -fcx-fortran-rules` (+ `-mcpu=native` on aarch64 - see
  docs/dev/compiler-flags.md). An optional `CXXFLAGS` file in a plugin folder adds
  compiler flags (last on the command line; no shipped plugin has one). A
  `LICENSE` file in a plugin folder = the plugin has a licence of its own:
  built from its files + the MIT SDK + pffft only, no `lib/` (see
  docs/dev/licensing.md; ism, flarm)
- `decoder --info` (JSON incl. `options` and `options_tsv` - the
  tab-separated copy kraken_doa's flat JSON reader parses: key, label,
  default, choices, help, and a sixth field "1" only for a hidden option,
  which a reader from before drops - a SECRET option (private-channel
  keys) is written hidden with a seventh field "1", no default or choices;
  its entries come from the receiver's secret store over wire SECRETS, never
  as a value, and output in a private scope (wire PRIVATE) is live only
  unless Kept: *decoder-secrets.md*; the panel's layout (`kp::Option`
  group / advanced / when, 2026-12-18) only on an option that sets one:
  JSON `"group"`, `"advanced":true`, `"when"`, tsv fields 8 - 10 (group,
  advanced "1" / "0", when; such a line writes fields 6 and 7 as "0" / "1"),
  group through `clean_text` (32 bytes), when through
  `kp::wire::option_when_clean` (`key=v[|v...]`, 256 bytes, else "") at both
  ends, kraken_doa also dropping a when whose key the plugin doesn't declare;
  `PluginOption::group / advanced / when`, passed to the page in `list_json`'s
  options only when set - nothing else in kraken_doa reads them (every other
  plugin's `--info` and registry entry byte-identical: checked on all 38);
  at most `kp::wire::OPTIONS_MAX` = 48 options per plugin (16 until
  2026-12-18: gnss's 20th and tempest's 21st - 22nd options were dropped and
  could not be set; the cap was only in `scan()` - DIGITAL_OPT, the VFO
  snapshot's options string and the page count nothing); read by
  `PluginRegistry::scan()` at startup, on `PLUGINS_RESCAN` (worker thread,
  `scan_async`) and after builds; `generation()` bumps when the list
  changes), `--serve` (live), `--file REC [--offset HZ] [--opt k=v]
  [--verbose] [--audio out.wav]` (offline test: same resampling / 10 ms
  blocks as live, cf32 / cu8 / cs16 / 16+24-bit IQ WAV, prints events +
  "VALID FRAMES: N"); `--channels M --uca R` on a recording of every
  antenna (sample-major): antenna 0 decoded (multichannel plugins: all),
  then `talker_bearings` - each talker's covariance from its own samples
  of every antenna (spans 40 ms inside, packets exact, each through its
  `freq_hz` / `bw_hz` channel or the plugin's band; > 0.25 s packets and
  same-channel overlaps dropped like TalkerDoa; the resampler's delay
  taken off) -> MUSIC, one source, kraken_doa's UCA (needs --rf)
- Offline memory (2026-11-20): `--file` reads the recording as a stream
  (`IqFile` / `McReader`: a 10 ms block read, converted, mixed, resampled
  with the NCO / msresamp state carried on, handed on, dropped - liquid's
  msresamp runs sample by sample, so the blocks give the samples of one
  whole-buffer pass); `--audio` is written as it comes. Peak RSS 6.9 MB for
  a 300 s one-antenna 2.4 MHz cu8 (was 1.4 GB per 60 s: the file + 8 bytes
  per complex sample; the OOM killer fired when several ran on 5-20 GB
  captures). `talker_bearings` already re-read its spans from the file
  (fseeko, 64 k-sample chunks); array plugins read blocks (a WAV too now).
  Pipes of raw samples are read as they come too, a multichannel one since
  2026-12-23 (one antenna was gathered as complex float first: 1.15 GB a
  minute at 2.4 MHz; `--start` works there now). Still in memory: a WAV from
  a pipe (its raw bytes) and the result lists (spans, packets, events' dedup keys).
  Byte-identical to the whole-file host on 86 old / new runs (every format,
  `--offset`, `--uca`, `--audio`, `--plots`, `--verbose`, `--start` /
  `--seconds`, pipes, the error paths, the trunk scenes, 60 s of a real
  capture; only lora's / cells' own CPU-time figures differ, as between two
  runs of one binary). `tools/digi_test` streams u8 / wav / cf32 the same
  way (its `dis` input is still loaded whole; see its header)
- Every antenna for `kp::Info::multichannel` plugins: `DigitalDecoder::push(..,
  mc, mc_m)` (the pipeline packs the block's channels as int16 x MC_SCALE
  only while `wants_multichannel()` and the block holds the coherent array:
  not multi-tuner, not fm_only), the Block carries them, `Engine::run`
  sends SAMPLES_MC chunks instead of SAMPLES to such a runner at the VFO's
  rate while no AFC correction is applied (invert = every antenna's Q
  negated; with one, one channel as before), same pos_map. digi_test `u8mc --channels M` feeds an interleaved recording
- Live (`Runner` in digital_decoder.cpp): the process is started on the
  decoder thread (`PluginProcess`, posix_spawn, non-blocking pipes), SAMPLES
  in 16k chunks (dropped, counted, when > 1 s behind - SAMPLES_MC /
  SAMPLES_ARRAY too; offline: blocking
  `flush_blocking`), replies polled after every block. Protocol: 8-byte
  header (type, len) + payload, types in kraken_plugin.hpp `kp::wire`
  (SYNC / SYNC_DONE drain the offline tests). The plugin's fd 1 is pointed
  at stderr (protocol on a dup), so a stray printf can't corrupt it; its
  stderr tail (30 lines) is in the status JSON (`plugins[].log`) and the
  panel's "Plugin output". Stopping a decoder closes every plugin's stdin
  first, then reaps them (parallel exit - AUTO has 6)
- Stale output (2026-12-23): a plugin up to ~1 s behind goes on reporting
  about the old frequency after a retune. `reset_all` sends SYNC, RESET, SYNC;
  `Engine::stale` drops, until the first SYNC_DONE (`Runner::out_fence`), what
  fills the view (facts, table rows / details, plots, choices, voice state)
  and, until the second (`reset_fence`), what was decoded (events, messages,
  raw, valid, audio, map points, talkers, freq_error, tune, video, trunk
  reports). In between comes what `reset()` itself sends: many plugins set
  their facts there, so one SYNC after the RESET would lose them. Always
  passed: `table_columns` / `table_keep` (most plugins send them once, and the
  host keeps them over a retune), the private scope, `keep_stream`, option
  states, removals. Until then only trunk reports were fenced: a decoder 0.5 s
  behind logged ~10 messages, map points and raw frames under the new
  frequency. A tune request is dropped too when blocks of another frequency
  are already queued (`DigitalDecoder::fed_rf`). `reset_all` also resets the
  resamplers and the mixers' phases (their filters held the old signal)
- Switching the decoder (2026-12-23): `set_mode` empties the queue and bumps
  `DigitalDecoder::selection()` in one step under `q_mu_`; a block pushed for
  an earlier selection is refused, the worker takes a block together with the
  mode it belongs to, and the old plugins' output after the switch is dropped
  (`Engine::superseded`). Before, up to 1 s of samples of the previous
  selection (and frequency) went to the new decoder
- No input (squelch closed, a stalled receiver, the end of a burst): the
  worker reads the plugins on - every 50 ms for 10 s after the last block,
  then every 500 ms (`Engine::idle_poll`) - so the last results arrive and an
  ended process is noticed; the restart waits for the next block (2026-12-23;
  before, they stayed unread until samples came again)
- No inherited fds: every child kraken_doa starts (plugins, `--info` runs,
  the Voice to Text helper, the AI bridge, curl downloads, the playback's
  generator; the tetra plugin's codec programs too) gets only its pipes /
  stdio - `spawn_fds::close_above_stdio` (`include/utils/spawn_fds.hpp`:
  `posix_spawn_file_actions_addclosefrom_np(3)` as the last file action,
  `closefrom(3)` after fork) - and kraken_doa's own sockets are created
  `SOCK_CLOEXEC` (tcp_client, gpsd, web mapper incl. accept4, geo_http; uWS's
  already were). Before (2026-10-15) a plugin held copies of the 8091 /
  8092 / gpsd sockets: heimdall kept the old 8091 connection (and queued
  data to it) after kraken_doa had reconnected
- Crash / malformed message -> event with the signal and last stderr line,
  restart after 2, 4 .. 30 s; missing / unbuilt plugin -> retried every 5 s
  (a snapshot may name a plugin this receiver lacks: accepted on replay,
  refused interactively). The exe's mtime is checked every 2 s: a rebuild
  restarts the decoder ("Rebuilt plugin loaded")
- Real-recording checks (2026-10-16, part 1 - downloads only in the job's
  scratch, reference decoders built there from source, results in each
  plugin README's Tests): uat (a CC1310 UAT capture = dump978; generator
  through dump978 48 / 48), flarm (none published - generator through
  flare's nrf905_demod: the FLARM preamble was inverted, fixed; OGN packets
  through the OGN tracker's own code), beacon406 (sigidwiki EPIRB IQ +
  F4EHY's dec406 set: the demodulator lost PDF-2 / a whole off-air burst on
  real carrier phase noise - per-bit phase pass, phase-robust sync, polarity
  from the bit sync), ils (a real VOR's radial = an independent measurement;
  its ident under voice made the 1020 Hz keyer read over 40 ms; ILS
  synthetic only), aprs (WA8LMF TNC test CD: 967 vs multimon-ng's 955 /
  660 vs 517; 17-byte AX.25 frames without a PID were dropped - fixed),
  pocsag (sigidwiki IQ + multimon-ng's samples = multimon-ng), v23 (its
  real recordings are gone, none public), generators of adsb (dump1090:
  every one of its 217 messages on its own capture + 111; of the
  generator's 197 it reads 144, all byte-identical), ais (AIS-catcher 7 / 7), radiosonde (rs1729 12 / 12
  RS41 + M20), dme (pulse shape = a real 40X)
- Real-recording checks, part 2 (2026-10-16): ctcss (sigidwiki CTCSS IQ:
  173.79 Hz = an independent tracker; a reverse burst's end had been moved
  0.5 s back to a carrier fade taken for a capture - fixed; the "DCS" IQ
  there is a 150 bit/s 21-bit code: nothing, correct; DCS synthetic only),
  wildlife (UAV-RT's published drone IQ of a real tag: found at 3x its
  period then "faster x3.0" - impulse blips made its pulses "groups", and a
  multiple-period start is now corrected; generator `chirp_hz`), lora
  (21 real Meshtastic packets from the public MQTT, real header +
  ciphertext modulated: the AES-CTR counter was little-endian in plugin AND
  generator - only 16 bytes decrypted; 11 -> 21 / 21; real Meshtastic IQ
  none), generators through dsdcc (DMR repeater IDs / CC, D-STAR headers,
  NXDN unit / TG exact; DMR direct mode and P25 not checkable there), p25 /
  tetra on sigidwiki IQ (WACN / system = the file names; MCC 228 / MNC
  8889), mpt1327 (the public "MPT1327-like" / taxi files aren't), ism
  generator through rtl_433 (all fields; the WH24 frame read as a WH65B -
  its tail, fixed). Not done: radar / ssr1030 / dtv / cells generators vs
  the live captures (their generators were built from those captures'
  measurements; no independent reference)

