# Hot paths, development tasks, key files, common issues, testing, dependencies

Moved verbatim from `kraken_doa_v2/CLAUDE.md` on 2026-10-24 (that file now keeps
only what every kraken_doa session needs, plus an index of these files). Not
loaded automatically. *Italic* topic names refer to the other files in this
folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`);
"above" / "below" meant elsewhere in the old file.

## Critical Performance Optimizations

### 1. IQ Conversion (MOST IMPORTANT)

**Current Implementation:** Simple scalar loop with compiler auto-vectorization

```cpp
for (size_t i = 0; i < num_samples; i++) {
    output[i] = std::complex<float>(
        input[i*2] / 127.5f - 1.0f,      // I
        input[i*2+1] / 127.5f - 1.0f     // Q
    );
}
```

**Why This Beats Manual NEON:**
- GCC -O3 -march=native auto-vectorizes this pattern
- 8.5% faster than manual NEON intrinsics
- Zero function call overhead
- Predictable memory access for cache optimization

**NEVER replace this with arm_neon.h intrinsics!** See `OPTIMIZATION_SUMMARY.md` for benchmarks.

**DC correction** (`convert_uint8_to_complex_float_tracked_dc`, used by the
data receiver): each channel's DC offset is an EMA of packet means (k = 0.05
per ~7 ms packet, corner ~1 Hz), subtracted from every sample. Subtracting
each packet's OWN mean was a ~150 Hz-wide notch at the centre (it removed a CW
beacon or AM carrier parked there). The seed is a flag, not NaN (written for
the `-Ofast` build of then, which assumed no NaNs).

### 2. Decimation Architecture

(The thread-local decimators / coefficient cache this section used to
describe are long gone.) Per VFO a `SharedDecimator`, per antenna a
`ChannelDecimState` (it follows the channel, not the pool thread): the
mixer (in front of, or folded into, the first stage) and a cascade of
`FirStage` block FIRs (every output computed straight from the stage's
buffer - no per-sample window pushes; regular / folded / halfband), split
as `planStages` finds cheapest, a block through the whole cascade in
1024-sample chunks (`DECIM_CHUNK`: the buffers stay in L1), a first stage
whose input isn't mixed in front filtering straight from the block (no
copy), every VFO in ONE pass per antenna (`decimateVfos`: a task per
antenna - per input array - running each VFO's cascade on a chunk while it
is in L1; the first task on the calling thread, the others on ONE
decimation pool shared by every VFO, `decimation_pool()`, cores + 1
threads; each VFO had its own pool of 8 until 2026-10-22: 51 threads with
three VFOs, 32 now). Details + measurements:
*Arbitrary VFO bandwidth* above (`tools/decim_bench.cpp`). Pi 5, one
antenna, hot caches, ns per input sample with the VFO off the tuner centre
(mixer included): ~2.1-3.5 up to 240 kHz, ~3.9-7.3 at 250 kHz - 1.2 MHz,
7.9-9.9 for the full-rate widths 1.2 - 2.4 MHz, 3.2 for 2.4 MHz (the mixer
alone). In the live pipeline a 12.5 kHz VFO with DoA and 5 antennas adds
~6-7 % of a core to kraken_doa (it was ~19 % before the chunking: memory-
bound, see *Arbitrary VFO bandwidth*); in user-space cycles at 2.4 GHz,
from one to three such VFOs ~2.7 % each with the shared pass (4.8 before),
from three to five ~3.1 each (the same before).

### 3. FFT Processing

**Per-Channel FFT Plans (pffft, see *FFT (pffft)*):**
- Each channel has dedicated `ChannelFFTContext` (plan, buffers)
- True parallel execution with zero mutex contention
- 5x parallelism on 5-channel system
- No planning / wisdom file: a pffft plan is made at once (FFTW needed
  `fft_wisdom.dat` + FFTW_MEASURE; a leftover file is unused, gitignored)

```cpp
ctx.plan = kfft_plan_dft_1d(fft_size, ctx.fft_in, ctx.fft_out, KFFT_FORWARD);
kfft_execute(ctx.plan);
```

**Power -> dB per bin (2026-10-22):** `bins_to_db` (fft_processor.cpp: the
spectrum, the beamformed spectrum; beamformer.cpp's SNR FFT the same) with
`fast_db10` (`include/utils/fast_log.hpp`: exponent bits + atanh series,
<= 6e-6 dB from the exact value) on straight runs - the DC-centring wrap is
done as two runs. The old loop wrapped its index with a mask, so it never
vectorized: a libm `log2f` per bin, 8.5 ns on the Pi 5 (its comment's
"hardware log2f / VLOG2" doesn't exist on ARMv8), ~29 % of kraken_doa's CPU
with no VFO decimated (~2.6 % of a core; per tuner FFT'd, so 5x that in
independent mode). Now 2.7 ns a bin on the Pi (glibc would vectorize
std::log2f in the straight loop too: 2.5), 0.39 ns on the dev PC's Ryzen
(MinGW has no vector log2f: 2.6 there) - one implementation, the same values
on every platform. `tools/fast_log_test.cpp` (93.6 M values 1e-15 .. 1e6 +
the three loop shapes timed)

### 4. FM Demodulation

**Discriminator:** `fm::discriminate` (`include/signal_processing/fm_discriminator.hpp`),
a polynomial atan2 in a plain loop the compiler vectorizes, within 3e-7 rad
of `std::atan2` (a libm call per sample: ARM has no atan2 instruction). No
AGC in front of it: a positive gain doesn't change an angle.
Elsewhere use the `std::` overloads, not the C names: libstdc++ before GCC 14 (Debian
12's GCC 12) has no `std::log10f` / `std::atan2f` / `std::sqrtf` ... (C89
functions' `f` forms) - only the C99 ones (`std::log2f`, `std::lrintf`,
`std::fmaf`).

**Liquid-DSP Resampling:** Multi-stage decimation for 48kHz audio output

**AM loops are set in seconds** (`recreateFilters`, re-run on every rate or
mode change): RF AGC tau 50 ms (AM only), envelope AGC tau 0.5 s, DC blocker 30 Hz.
Fixed per-sample constants put their corners at kHz at wide VFOs and stripped
the AM audio's lows.

**FM only (DoA and beamforming off):** only the VFOs heard (🔊) run (+ those with a decoder / Transcribe / audio recording), decimating
only the listened-to channel (squelch reads the main FFT, not decimated data),
and the receiver converts only that channel. None of them (every VFO muted,
no decoder): nothing is decimated - until 2026-10-22 that empty list took
the several-VFO branch of the pass (`reserve(size - 1)`: length_error) and
kraken_doa terminated (found while profiling; the build from before
arbitrary widths did the same).

**DIGITAL VFOs** aren't FM-demodulated for audio: `clock_samples()` only counts
how many audio samples a block is worth; the audio is the decoded voice.

### Sample blocks and the covariance (2026-12-24)

- `include/utils/sample_pool.hpp`: a packet's 128 KB per-antenna blocks are
  recycled, last returned first (still in cache). Allocated afresh, each was
  zero-filled on cold memory. `get(n)` holds OLD samples: overwrite all n.
- The spectrum's FFT owns the packet's block (moved, not copied; a copy only
  while the bearing spectrum is on). The 16 MB persistent buffer is gone.
- `include/signal_processing/covariance.hpp`: lower triangle from one float
  stream per antenna, summed over 256 samples in float, then in double.
  MUSIC reads its snapshots in place from a ring per channel.

- A block holding a full MUSIC frame (a wide VFO) skips the ring
  (`planFrame()` / `frameFromBlock()`): the covariance is read from the block
  itself, so its bearings come from the newest packet, not ~2 packets back.
- The first VFO that takes the whole band (decimation 1, offset 0) borrows
  the packet's blocks (`VfoBlock::own`, `DecimatedData::lender`) instead of
  copying them. It only reads them and swaps them back when every consumer is
  done; FM copies its one antenna. Others get a copy.

Measured 2026-12-24. *Before* = 5d0164cb, *step 1* = the points above up to
the covariance, *now* = everything. Pi 4 (1.8 GHz) with a calibrated KrakenSDR,
2.4 MHz, % of one core, kraken_doa / heimdall, 0 sets dropped:

| VFO | Before | Step 1 | Now, TCP | Now, shared memory |
|---|---|---|---|---|
| 2.4 MHz, narrow FM | 190 / 103 | 88 / 66 | 60 / 65 | 57 / 62 |
| 2.4 MHz, DIGITAL, no decoder | 190 / 103 | 65 / 65 | 39 / 67 | 35 / 62 |
| 2.4 MHz, ADS-B plugin (kraken_doa / the plugin; 2 runs of 20 s) | - | 122-187 / 46-69 | - | 75-76 / 31 |
| narrow FM | 50 / 65 | 44 / 66 | 43 / 65 | 41 / 63 |
| wideband FM | 69 / 65 | 50 / 64 | 51 / 65 | 48 / 64 |
| three VFOs | - | 58 / 65 | 58 / 65 | 56 / 62 |

Memory, wide VFO: 148 -> 34 MB (43 with the shared ring). heimdall gains
because both apps share the Pi 4's memory bandwidth.

Pi 5, fake heimdall over TCP, beside a live receiver, Mcycles (user) a packet:

| VFO | Before | Step 1 | Now |
|---|---|---|---|
| 2.4 MHz, narrow FM | 12.9 | 8.9 | 6.6 |
| 2.4 MHz, DIGITAL | 12.2 | 7.4 | 5.0 |
| wideband FM / narrow FM (one run) | 7.9 / 5.6 | 5.6 / 5.1 | 5.3 / 5.0 |
| three VFOs | 8.1 | 7.3 | 7.3 |

Count a packet, not a second, there: the fake heimdall sends only 95-150
packets a second on a busy Pi, which skews Mcycles/s either way.

Output: FM within -120 dB of the old one, AM / SSB / CW bit-identical, MUSIC
within 5.2e-7 (6420 frames, 48 setups; block against ring 3.2e-7). The ADS-B
debug playback gives the same six aircraft at the same bearings.

### 5. MUSIC Algorithm

**Eigenvalue Decomposition:** Eigen library with SelfAdjointEigenSolver
- Optimized for Hermitian correlation matrices
- NEON vectorization enabled automatically
- Pre-allocated working matrices

**Snapshot Management:** Circular buffer with power-of-2 size
- Bitmask indexing (no modulo)
- Overlap processing for temporal smoothing

**Performance:** 256 snapshots, 5 channels → 8-12ms total

**Frame size cap:** `snapshot_length x num_snapshots` <= `MAX_FRAME_SAMPLES`
(65536). Every MUSIC buffer is complex<double> and scales with it - the old
2048 x 128 maximum was ~200 MB per VFO. `setConfig` lowers num_snapshots to
fit; the MUSIC_SNAPSHOT_LENGTH handler echoes the lowered count
(MUSIC_NUM_SNAPSHOTS) so browsers and the settings file follow.

**Retune / calibration gate:** DoA processing is skipped while heimdall
calibrates: the per-packet noise flag plus `NOISE_QUIET_MS` (250 ms - the
decimators' filter memory, <= ~25 ms) and, after a retune, a hold of at least
`RETUNE_DOA_MIN_HOLD_MS` (500 ms) that lasts while heimdall reports
WAITING_FOR_STABILITY (its post-retune cooldown: compensation reset, noise
off). Was a fixed 4 s hold + 750 ms. First new bearing ~4 s after a retune
with heimdall's 3 s cooldown (~1.6 s with 500 ms).

**Debug switch** (2026-11-27, the user: "a Debug checkbox at the bottom ...
DoA continues working while the noise source is on"): the sidebar's last
control (footer box), `DOA_DEBUG:0|1`. One flag in the receiver for every
page (`doa_debug_enabled()`, doa_logger.cpp): the generic sync_cmd echo, and
a connecting page gets it with the live toggles (`get_connect_sync_messages`).
Not in the settings schema, not replayed: off at every start. The switch
shows the receiver's state only (it goes back until the echo ticks it), and
is disabled (the reason in its title) from each connection until the
receiver reports it on connect: an older kraken_doa echoes any command, so
its echo ticked the switch with DoA still held; a click then sends nothing.
- Two gates: `doa_is_calibrating()` (noise flag + `NOISE_QUIET_MS`) stays
  the gate of everything that stores or sends bearings; `doa_display_held()`
  = that unless Debug is on. With Debug on only these run through the noise:
  MUSIC (data_receiver.cpp: `music_held` = retune hold, or the noise gate
  without Debug) - so the page's DoA plots and the beamformer's steering -,
  the bearing spectrum (not parked "calibrating"), DOA_value.html (no
  freeze). The retune hold, the stale-calibration park and parking outside
  coherent mode are unchanged.
- Kept on `doa_is_calibrating()`: talker DoA's blocks and array plugins
  (data_receiver.cpp; so a VFO on the Digital squelch, whose DoA comes from
  talker DoA, stays held), the DoA logger, the web mapper, mobile DF / array
  calibration (rdf_mapper), Signal ID, the VFO level, the noise floor, the
  assistant's `calibrating`, the scanners (scanner_manager directly).
- Frames from noise-source blocks are marked: the data receiver tells MUSIC
  per block (`setNoiseInput(doa_is_calibrating())`); each switch drops the
  accumulator, the covariance average and the auto source count, so no frame
  mixes noise-source and antenna samples (without Debug the >200 ms input
  gap did that). Such a frame is published but `isResultNoise()` until the
  next clean one, and never reaches the frame tap (talker DoA). What reads
  frames to store or send skips it like a stale one: `capture_doa_records()`
  (logger, web mapper; DOA_value.html takes them only with Debug on - its
  freeze serves the last message without one), rdf_mapper, Voice to Text's
  DoA, the assistant's `vfo_doa`. Without Debug no frame is ever marked.
- The page: the DoA panel's dim for phase states 0-3 is lifted while Debug
  is on and the noise source is on (the cooldown, 5, still dims).
- Tests (fake heimdall, 5-element UCA, a CW at 70 deg, the noise source as
  identical noise on every antenna, 5-8 s bursts; two pages, the 8081 page
  polled every 100 ms, the logger as CSV at 0.1 s, the web mapper's local
  socket): Debug off - page DoA, 8081 and bearing spectrum held as before.
  Debug on - MUSIC frames every ~100 ms, the 8081 page a new frame per poll;
  turned off mid-burst (from the other page) - held at once, 8081 back to
  the last clean bearing (290); logger and web mapper: no record from a burst
  (+250 ms) in any phase, every bearing 289-291; first clean bearing ~0.3 s
  after a burst; Debug off after a restart that it was on before, never
  in doa_settings.json. Identical noise on a UCA has no
  single bearing: every azimuth fits to within 1e-6 (r 0.5 m at 100 MHz;
  1e-14 at r 50 mm), the peak falls on a multiple of 36 deg (the 5-element
  ring's 10-fold ripple) and changes frame to frame (at r 50 mm anywhere);
  the first ~0.3 s of a burst give mixed bearings. This page against a
  receiver without the switch (doa-debug 2118d13): disabled, the reason on
  hover, a click on it or its label sends nothing, no page errors; the
  receiver restarted under an open page: disabled while it is down, usable
  (and off) at the new one's report.

**Calibration bursts in the UI:** the receiver pushes `{"cal_live":{phase_state,
noise_source}}` the moment a packet's phase state or noise flag changes (the
500 ms system_status was too slow for a ~0.4 s retune burst) and restarts the
spectrum EMA on every noise switch. The page's calibration badge follows
cal_live; the waterfall marks noise-on rows with an orange strip in the left
margin, and auto-range holds through a burst (+1 s) - ranging a noise frame
(no antenna signals) collapsed the colour scale, which turned the waterfall red
for up to 500 ms past the burst, over rows that already showed the antennas.

**Input continuity:** the accumulator is cleared on a gap > 200 ms, a sample
rate change or a VFO offset change, and the data receiver retunes MUSIC from
the offset each block was decimated with (not the VFO's live one), so a frame
never mixes samples mixed down at two offsets.

### 6. Memory Management

**Thread-Local Storage:**
```cpp
thread_local std::vector<std::complex<float>> buffer;
buffer.reserve(expected_size);  // Pre-allocate once
```

**Move Semantics:**
```cpp
queue.push(std::move(data));  // No copy, transfer ownership
```

**Malloc Arenas:**
```cpp
mallopt(M_ARENA_MAX, 32);  // In main.cpp for 23-28 threads
```

**Which blocks are used again** (2026-12-25): every allocation, copy and fill of
8 KB or more was traced by call path in both apps and the ISM decoder, in nine
setups (narrow / wide FM, decoder, three VFOs, each beamforming mode, bearing
spectrum + Signal ID, IQ recording), over shared memory and TCP. heimdall, the
receive path, the decimation, the FFTs and the plugin pipe allocate no block
per packet. Two did, and since `M_MMAP_THRESHOLD` is fixed each cost page faults:

- the beamformer's output (128 KB a packet at 2.4 MHz): now from `sample_pool`,
  returned by the audio thread or at the end of the packet;
- the recorder's chunk (160 KB a packet, full band, 5 antennas): the writer hands
  up to 32 written ones back (`IqSession::spare`, 5 MB while recording).

Percent of one core of kraken_doa, all / in the kernel, before -> after (page
faults a second); Pi 4 with a KrakenSDR, 8 runs of 10 s each; Pi 5, simulated
dongles beside a live receiver, 12 runs. Standard error of "all": 1.2 - 2.3:

| 2.4 MHz | Pi 4 | Pi 5 |
|---|---|---|
| not beamformed (unchanged code) | 63 -> 64 / 5.2 -> 4.9 (0) | 37 -> 35 / 6.5 -> 5.5 (0) |
| DAS | 75 -> 72 / 9.7 -> 5.2 (4835 -> 1) | 45 -> 41 / 9.5 -> 6.5 (1319 -> 0) |
| MVDR | 77 -> 73 / 9.7 -> 5.3 (4834 -> 0) | 43 -> 43 / 8.5 -> 6.5 (1318 -> 1) |
| FD-DAS | 126 -> 118 / 12.6 -> 6.8 (4836 -> 4) | 67 -> 63 / 9.7 -> 7.0 (1327 -> 17) |
| recording IQ, narrow VFO | 72 -> 70 / 17.9 -> 14.4 (6007 -> 3083) | 43 -> 40 / 12.6 -> 9.8 (1612 -> 1) |

The Pi 4 wrote to its SD card, the Pi 5 to memory: an SD card's pauses queue
more than 32 chunks, those are still fresh ones.
Bit-identical output in all four modes with junk in the reused blocks; a
recording equals another client's capture byte for byte, also on a disk that
stalls. `tests/suites/fresh-memory` watches both. What is left are copies with a
purpose: the USB buffer (24 MB/s), FM's antenna and the decoder's 16-bit samples
(19 and 48 MB/s at 2.4 MHz), a second full-rate VFO (19 MB/s an antenna), the
spectrum's block while the bearing spectrum is on (19 MB/s).

Measured and not done (2026-12-22, i7-11800H, 5 channels):
- **A pool of IQ packet buffers** between the receiver and the decimation
  thread: allocating per packet causes no page faults (the heap stays warm);
  the pool saved the receiver ~40 us a packet and cost the consumer ~20 us
  (the reused buffer sits in the other core's cache) - 0.2 % of a core net,
  lost in the noise of a whole receiver, for the risk of old samples passing
  as new. Pi 4 (benchmark of the two threads alone): 438 instead of 520 us a
  packet, 1.2 % of a core.
- **`decimate_fft_compressed` straight to bytes**: 20-30 us a frame at 20
  frames/s, and only while a client without spectrum views (type 0 / 6) is
  connected.

## Common Development Tasks

### Adding New Signal Processing Features

1. **Location:** Add to `src/signal_processing/`
2. **Header:** Create corresponding header in `include/signal_processing/`
3. **Integration:** Update `data_receiver.cpp` to call your processor
4. **UI Control:** Add WebSocket command in `control_handler.cpp`
5. **Message:** Add JSON builder in `message_builders.cpp`
6. **Rebuild:** `make rebuild`

### Modifying Bandwidth Options

A VFO takes any width (*Arbitrary VFO bandwidth* above), so there is no list
to edit for that. `BANDWIDTH_OPTIONS[]` (`include/config.hpp`) is only the
index list older pages / files / scripts use (`SET_DECIMATOR_BW:id:index`,
DECIMATORS field 2) - don't reorder it. The limits are `VFO_BW_MIN_HZ` /
`VFO_BW_MAX_HZ`; the decimation stays integer (no resampling) by a divisor
of `SAMPLE_RATE_HZ` (`decimation_for_bandwidth`); the page's efficient sizes
(`BW_EFFICIENT`) are computed the same way - keep the two alike.

### Updating Web UI

1. **File:** Edit `kraken_doa.html`
2. **No rebuild needed** (loaded at runtime by `websocket_server.cpp`)
3. **Protocol:** Match message format in `message_builders.cpp`
4. **Testing:** Refresh browser (hard reload: Ctrl+Shift+R)

**Sidebar width (desktop):** the handle on the sidebar's right edge
(`#sidebar-resizer`, `initSidebarResize()`) drags it between 230 px and
min(720 px, 60% of the window); double-click = default. The sidebar keeps
its 290 px layout and is scaled with CSS `zoom` (`--sb-zoom` = width / 290),
so text, buttons and inputs grow with it. Width kept in localStorage
(`kraken_sidebar_w`), re-clamped on window resizes, then a window `resize`
refits the spectrum / waterfall. Mobile drawer: zoom 1, no handle. Anything
inside the sidebar positioned with `position:fixed` from
`getBoundingClientRect()` must divide by the zoom (see the help tips'
`place()`)

### Adding WebSocket Commands

1. **Handler:** Add to `control_handler.cpp` in the `if/else if` chain.
   Commands are plain text `PREFIX:value`. Throw `CommandRejected` for an
   invalid value (it is then neither persisted nor echoed to browsers); call
   `set_applied()` when the handler clamps/normalizes, so the applied value -
   not the raw request - is what gets saved and synced
2. **Persistence / sync:** add the prefix to the schema in `settings_store.cpp`
   to remember it, and to `is_replayed_command()` to replay it to newly
   connecting browsers
3. **Message Builder:** Add function in `message_builders.cpp` if it needs one
4. **Test:** Send from browser console: `ws.send("YOUR_CMD:value")`

### Performance Profiling

```bash
# Install perf
sudo apt-get install linux-perf

# Record with call graph
sudo perf record -g -F 99 ./kraken_doa

# Analyze results
sudo perf report

# Check context switches (should be <10,000/sec)
sudo perf stat -e context-switches ./kraken_doa

# View live stats
sudo perf top
```

## Key Files Reference

**Entry Point:**
- `src/main.cpp` - main(): mallopt() for multi-threaded malloc performance, thread initialization
  - Memory (2026-12-25): blocks of 128 KB and more get their own pages (`M_MMAP_THRESHOLD`, fixed). Left to glibc the limit rises with every big block freed, a decoder's backlog (at most a second: 67 MB at 2.4 MHz with five antennas) lands in the threads' arenas and stays there: 464 of 569 MB held were free after 6 h of changing setups on a 1 GB Pi 4, which swapped and dropped samples; `malloc_trim` gave little back (65 -> 56 MB on a PC). Every new block then costs page faults, so blocks made per packet must be reused: `sample_pool`, and `DigitalDecoder::take_block()` (without it a wide decoder VFO cost 13 points of a core more on a Pi 4; with it nothing measurable). PC, decoder thread starved, 32 setups: 154 MB before the Pi performance branch, 65-106 on it, 21 now.

**Configuration:**
- `include/config.hpp` - All compile-time constants
- `include/globals.hpp` - Global state declarations
- `include/types.hpp` - Shared data structures

**Critical Hot Paths:**
- `src/utils/iq_converter.cpp:convert()` - IQ conversion (auto-vectorized)
- `src/signal_processing/shared_decimator.cpp:decimateVfos()` - every VFO's decimation, a task per antenna (`ChannelPass::chunk` per VFO and chunk; `FirStage::produce`: the FIR kernels)
- `src/networking/data_receiver.cpp:data_receiver_thread()` - Main data ingestion
- `src/networking/data_receiver.cpp:decimation_processor_thread()` - Decimation coordination
- `src/networking/data_receiver.cpp:fft_processor_thread_per_channel()` - Per-channel FFT workers

**UI Communication:**
- `src/networking/websocket_server.cpp:web_server_main()` - WebSocket event loop
- `src/control_handler.cpp` - Command processing
- `src/message_builders.cpp` - JSON/binary message construction
- `kraken_doa.html` - Browser UI (no rebuild needed to modify)

## Common Issues and Solutions

### Audio Dropouts or Crackling

**Symptom:** Browser audio stutters or has gaps

**Root Cause:** Audio sample rate mismatch between config and browser

**Solution:**
1. Open browser console (F12)
2. Look for: "AudioContext created with native sample rate: XXXXX Hz"
3. Edit `include/config.hpp`: Set `AUDIO_SAMPLE_RATE` to match (usually 48000 or 44100)
4. Rebuild: `make rebuild`

### FFT Display Frozen

**Symptom:** Spectrum display not updating

**Check:**
1. Is Heimdall server running? `echo '{"command":"get_status"}' | nc localhost 8092`
2. TCP connection: Check console for "Connected to data server" message
3. WebSocket: Browser console should show WebSocket connection established
4. Data flow: `make run` output should show periodic raw buffer stats

### High CPU Usage on Raspberry Pi

**Symptom:** CPU usage >90% constantly

**Solutions:**
1. Reduce active channels (process fewer channels)
2. Narrow the VFOs (a smaller bandwidth = a higher decimation); between 1.2
   and 2.4 MHz a VFO runs a full-rate filter - 1.2 MHz or 2.4 MHz exactly is
   cheaper (the BW box's tooltip says what rate a width runs at)
3. Disable DoA processing if not needed: `doa_enabled = false` via WebSocket
4. Check thread count: Should be ~23-28 threads (expected)

**Not a solution:** Reducing thread count below optimal will decrease throughput

### Compile Errors After Modifying Headers

**Symptom:** Old definitions still referenced after header changes

**Solution:**
```bash
make distclean  # Remove all build artifacts AND dependencies
make            # Full rebuild with fresh dependency tracking
```

**Why:** Dependency files (`.d`) may have stale information

### uWebSockets Build Failures

**Symptom:** Missing headers from `uWebSockets/src/`

**Solution:**
```bash
make distclean       # Remove local uWebSockets
make check-uws       # Force fresh clone with --recursive
```

**Why:** Submodules may not have been initialized properly

## Performance Benchmarks (Raspberry Pi 4)

| Component | Operation | Time | Throughput |
|-----------|-----------|------|------------|
| IQ Conversion | 65536 samples | ~5µs | 12 GB/s |
| Decimation | 5ch × 16384 samples | ~2ms | 40 MS/s |
| FFT | 1024-point | ~150µs | 6.8M FFT/s |
| FM Demod | 1024 samples | ~15µs | 68 MS/s |
| MUSIC | 256 snaps, 5ch | ~10ms | 100 DoA/s |

**System-Level:**
- Packet processing: 50-80 packets/sec sustained
- CPU utilization: 75-85% (expected with thread oversubscription)
- Cache hit rate: ~60% (acceptable for real-time streaming)
- Memory bandwidth: ~70% utilized

## Testing Workflow

**Manual Testing:**
1. Ensure Heimdall server is running first (`../heimdall_v2/`)
2. Wait for server phase compensation to converge (~60s)
3. Start client: `make run`
4. Open browser: `https://localhost:8080` (accept self-signed cert)
5. Verify FFT display updates in real-time
6. Test FM: Enable and check audio playback
7. Test DoA: Enable and verify direction estimates
8. Test bandwidth: Change via UI dropdown, verify smooth updates

**Performance Testing:**
```bash
# Profile with perf
sudo perf record -g ./kraken_doa
# Run for 30-60 seconds, then Ctrl+C
sudo perf report

# Monitor context switches
sudo perf stat -e context-switches -I 1000 ./kraken_doa

# Check cache behavior
sudo perf stat -e cache-references,cache-misses ./kraken_doa
```

## Dependencies

**Required System Libraries:**
- (no FFT library: pffft is vendored in `external/pffft`; no
  `libliquid-dev`: liquid-dsp is built from source - below)
- `libeigen3-dev`: MUSIC DoA algorithm (eigenvalue decomposition)
- `libssl-dev`: SSL for WebSocket server (HTTPS required for Web Audio API)
- `libopus-dev`, `zlib1g-dev`, `libsqlite3-dev`: audio, compression, settings
- `build-essential`, `cmake`, `git`, `pkg-config`: Build tools (cmake + git
  also fetch and build liquid-dsp)

**Vendored Dependencies:**
- `uWebSockets/`: HTTP/WebSocket server (auto-installed by Makefile)
- `liquid-dsp/`: filters / decimators / resamplers (MIT), fetched at a
  pinned commit and built as a static library without FFTW / libfec by
  `liquid.mk` (see *liquid-dsp*)
- `external/pffft/`: the FFT (see *FFT (pffft)*)
- `concurrentqueue.h`: Moodycamel lock-free queue (header-only, in `include/`)

**Install All:**
```bash
make deps  # Ubuntu/Debian
```

## Additional Documentation

- `OPTIMIZATION_SUMMARY.md`: Detailed performance analysis and benchmark results
- `AGENTS.md`: Development workflow and contribution guidelines
- `../CLAUDE.md`: suite-wide rules; `../docs/dev/`: the long-form suite notes (suite-reference.md, run-and-deploy.md, windows.md, librtlsdr-fork.md, macos.md, compiler-flags.md, licensing.md)
- `../heimdall_v2/CLAUDE.md`: Heimdall server architecture
- `Makefile`: Build system reference (see `make help`)

## Design Principles

**From Performance Optimization Experience:**

1. **Compiler auto-vectorization > manual SIMD**
   - GCC is very smart with simple loops
   - ARM NEON support is excellent in modern GCC
   - Manual intrinsics add complexity without benefit

2. **Thread-local storage eliminates allocations**
   - Zero-cost per-call pattern
   - Perfect for streaming workloads
   - Avoids lock contention

3. **Cache locality > excessive parallelism**
   - L1 cache is 100x faster than RAM
   - Thread-local data stays hot
   - 6-7x thread oversubscription is intentional (I/O bound)

4. **Hardware math functions on ARM**
   - `std::atan2` is a libm call, not an instruction: per sample use `fm::atan2_fast`
   - `sincos()` faster than separate `sin()`/`cos()`

5. **Power-of-2 buffer sizes**
   - Bitmask indexing (no modulo)
   - Cache-aligned naturally
   - Compiler optimization friendly

6. **Measure first, optimize second**
   - Profile to find real bottlenecks
   - Don't assume what's slow
   - Benchmarks are essential

## Port Reference

**DoA Client:**
- **8080**: Web interface (HTTPS + WebSocket)
- **8081**: Plain HTTP DoA value page (Android app)
- Connects to Heimdall server ports 8091 (data) and 8092 (control)

**Heimdall Server** (in `../heimdall_v2/`):
- **8070**: Web interface (HTTP + WebSocket)
- **8091**: TCP data server (multi-channel IQ streaming)
- **8092**: TCP control server (JSON commands)
- **1234**: RTL-TCP server (rtl_tcp compatible)
