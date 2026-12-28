# heimdall configuration (config.h, ingest robustness, realtime scheduling)

Moved verbatim from `heimdall_v2/CLAUDE.md` on 2026-10-24 (that file now keeps
only what every heimdall session needs). Not loaded automatically. *Italic*
names refer to sections of the other files in this folder (index:
`README.md`); "above" / "below" meant elsewhere in the old file.

## Configuration

All runtime configuration is in `config.h` at the project root:

**Key Settings:**
- `NUM_DEVICES`: compile-time CEILING on device count (default 8). The runtime
  count is `active_num_elements`: `-n` flag > persisted `num_elements` setting
  > count of expected serials attached on USB (`--serials s0,s1,...`, default
  "1000".."1007" — Kraken convention extended to the ceiling, so a stock
  KrakenSDR auto-detects 5 and a KerberosSDR 4). Change
  at runtime via the web UI "Array Elements" selector / `NUM_ELEMENTS:<n>` WS
  command / `set_num_elements` control command (devices reopen + full recal;
  see `src/sdr/pipeline_control.cpp`; refused with "heimdall is still starting"
  until the first pipeline start is through). Unopened dongles stay free on USB for
  other programs
- `REF_CHANNEL`: Reference channel index (default 0)
- `CENTER_FREQ`: RF center frequency in Hz (default 100 MHz)
- `SAMPLE_RATE`: Sample rate in Hz (default 2.4 MSPS)
- `NUM_SAMPLES`: Samples per FFT (must be power of 2, default 16384)
- `GAIN`: Gain in tenths of dB (default 496 = 49.6 dB)
- `WEB_PORT`: Web interface port (default 8070)
- `RTL_TCP_PORT`: RTL-TCP server port (defined in types.hpp, default 1234)
- `TCP_DATA_PORT`: Multi-channel data streaming port (defined in types.hpp, default 8091)
- `TCP_CONTROL_PORT`: JSON control interface port (defined in types.hpp, default 8092)

**Optimization Flags:**
- `ENABLE_BIAS_TEE`: Enable bias-tee on all devices (default 1)
- `USB_RESET_ON_INIT`: Reset USB on initialization (default 1)
- Uses ARM NEON vectorization on aarch64, automatically falls back to scalar on x86_64
- Compiled `-O3 -fno-math-errno -fcx-fortran-rules` + `-mcpu=native` on
  aarch64 (`-march=native` x86_64; docs/dev/compiler-flags.md). The
  correlation's whole-array |z| loops use `std::sqrt(std::norm(z))` / a
  norm compare - `std::abs` of a complex is a `hypotf` call per element

**Coherence / Ingest Robustness:**
- `RTL_USB_BUF_COUNT`: librtlsdr async USB transfer buffers (default 32 ≈ 218 ms cushion @ 2.4 MSPS; 0 = library default 15). Wider ring = more slack before the RTL2832 FIFO overflows if the reader thread stalls.
- `L2_RAW_MAX`: L2-raw staging depth cap (default 16). Bounds added latency under conversion overload; the per-device sample pool is sized from this.
- `CONVERT_THREADS`: threads that convert a set's channels in parallel, the conversion worker included. Default 0 = automatic: CPUs - 1, at most 3. A number > 0 is used as it is (1 = the serial loop). The environment variable `HEIMDALL_CONVERT_THREADS` overrides it at startup. Logged at startup as `Conversion: N thread(s) ..., blocks of B`. Measurements: `architecture.md` *Parallel conversion*.
- `CONVERT_BLOCK`: samples a channel's set is converted in at a time, each block through every stage before the next (default 2048; 0 = the whole set). Keeps each conversion thread's buffers small - without it parallel threads slowed each other down on a Pi 4. The output does not depend on it (`tools/convert_blocks/convert_blocks_test.cpp` checks that bit for bit). The environment variable `HEIMDALL_CONVERT_BLOCK` overrides it at startup.
- `HEIMDALL_TEST_CONVERT_STALL=<every>:<ms>` (environment only, TEST ONLY; unset in normal use): the conversion worker sleeps `<ms>` (1-10000) after every `<every>`-th set, so it falls behind and the drain drops sets at the L2-raw cap on a machine that keeps up - for checking the drop count (`raw_sets_dropped`), its stderr line and the 8091 gap signal (`phase_state` bits 16-31). Logged at startup as a TEST setting.
- `STUCK_DEVICE_MAX_TIMEOUTS`: consecutive 100 ms drain timeouts on one device before declaring coherence lost (default 30 ≈ 3 s).
- `RT_PRIO_USB_READER`, `RT_PRIO_SAMPLE_DRAIN`: SCHED_RR realtime priorities (best-effort). The conversion worker deliberately runs at normal priority; `RT_PRIO_CONVERT_BOOST` / `CONVERT_BOOST_*` raise it in bursts while it is behind (`HEIMDALL_CONVERT_BOOST=0`: never).
- `LAG_NO_PEAK_WARN_S` (60), `LAG_NO_PEAK_RATIO` (8.0), `LAG_NO_PEAK_READINGS` (32): the no-peak warning (warning only, nothing is restarted - except for a channel the phase recalibration's lag check handed to its servo, and that check itself treats 2 no-peak readings as a coherence loss: `calibration.md`) - a channel still acquiring lag after 60 s of servoing on the noise source whose median correlation peak / mean magnitude over its last 32 readings is below 8 gets one stderr line per calibration attempt and is listed in the status JSON's `lag_no_peak`. Measured basis and what fixes it: `calibration.md`, *No-peak warning*.
- `ENABLE_COHERENCE_MONITOR`: low-rate streaming coherence backstop (default **0/OFF**). A differential cross-correlation heuristic; needs ≥3 elements and on-hardware threshold tuning before enabling (a false positive triggers a disruptive ~30–60 s recalibration). The application-level detectors (L1 overflow / pool exhaustion / stuck device) are always on and cover the high-CPU-load case.

**Realtime scheduling (optional):** the USB readers and sample drain use SCHED_RR if the process is granted it. Without privilege they run at normal priority (safe default). To enable: add `<user> - rtprio 30` to `/etc/security/limits.conf` (or grant `CAP_SYS_NICE`). limits.conf only covers PAM logins: the boot service (`install-pi-service.sh`) sets `LimitRTPRIO=30` in its unit instead. Measured on a Pi 5 (2026-11-21, the test user with `ulimit -r` 30, per thread from `/proc/<pid>/task`): the five `rtl-rx` readers run SCHED_RR 20, `sample-drain` SCHED_RR 15, `convert` SCHED_OTHER, and `mlockall` succeeds ("Memory locked (mlockall, on fault)"); `operating-modes.md`, *On the Raspberry Pi 5*.

**Memory locking (optional, Linux only):** at startup, before the dongles open, `lock_process_memory()` (`core/utils`) calls `mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)`, so the pages the process has touched stay in RAM and a realtime thread can't stall on one being swapped out or reclaimed. `MCL_ONFAULT` locks pages only as they are touched: each thread's 8 MB stack is not faulted in and pinned whole. `VmLck` in `/proc/<pid>/status` counts every locked mapping's full size, so it is far larger than `VmRSS`. The cost: glibc returns freed memory of a thread's malloc arena, and a finished thread's cached stack, with `madvise(MADV_DONTNEED)`, which fails on a locked mapping - so that memory stays resident and resident memory follows its high-water mark. Measured on x86_64 with a 5-channel KrakenSDR (2026-11-12, start through calibration to CONVERGED, 65 s): VmRSS 98.6 MB with and without the lock, VmLck 1.9 GB with it; a long run with recoveries and element-count changes was not measured. The benefit itself is expected, not measured: no page-fault-caused packet drop has been recorded. There is no fallback to plain `MCL_FUTURE` on a kernel without `MCL_ONFAULT` (before 4.4). It runs only with an unlimited `RLIMIT_MEMLOCK` - the soft limit is raised to unlimited if the hard limit is unlimited or the process has `CAP_SYS_RESOURCE` - because the kernel counts each locked mapping's full size against a finite limit and later allocations and thread creation fail once it is reached. Otherwise it logs one line to stderr and heimdall runs as before. To enable: `<user> - memlock unlimited` in `/etc/security/limits.conf`; the boot service sets `LimitMEMLOCK=infinity`, docker-compose `ulimits: memlock: -1`. install.sh and `install-pi-service.sh` grant it next to rtprio. The terminal dashboard's SYSTEM line shows the result (`memlock on` / `off`; `n/a` off Linux). Windows and macOS: not implemented (a no-op).

## The runtime settings file (`heimdall_settings.conf`)

`src/core/settings.cpp` keeps what is changed at runtime in
`heimdall_settings.conf` in the working directory (`key=value` lines,
written atomically on change, read once at startup; the full key list is
the comment at the top of `src/core/settings.hpp`). An unknown key is
ignored, a missing one keeps the default, so an older file loads as it is.

**Station identity** (added 2026-11-28; `../../../docs/dev/station-identity.md`,
`src/core/station_identity.*`): kraken_doa's Station Information, as the
last `set_station_identity` on 8092 sent it.

| Key | Value | Default |
|---|---|---|
| `station_callsign` | the callsign as a JSON string literal (`"..."`, escaped like JSON), so leading / trailing spaces, `#` and `=` survive the line format; an unquoted value (a hand edit) is taken as it is, up to a ` #` comment | `""` (never set: the page shows the host name) |
| `station_color` | a swatch id (`station::SWATCH_IDS`); any other value loads as `none` with one stderr line | `none` |

Both values pass the same sanitizer as the command on load (control
characters removed, at most 64 bytes of UTF-8); a quoted callsign with a
malformed escape is ignored (stderr line, `""`). Both keys are written on
every save. The identity has its own mutex (`station::get` / `set`);
`settings::save()` reads it under `g_settings_mutex` (that order only).

