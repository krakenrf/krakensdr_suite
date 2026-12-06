# heimdall_v2/CLAUDE.md

heimdall: the C++20 server that opens the RTL-SDR dongles, keeps them
sample-coherent (lag servo + phase calibration on the noise source) and
streams the compensated IQ on 8091, with JSON control on 8092, RTL-TCP on
1234 and a web UI on 8070. The suite-wide rules in `../CLAUDE.md` apply
here too; this file adds what heimdall work needs. Details are in
`docs/dev/` (not loaded automatically) - read the file for the area you
are changing:

| Area | Read |
|---|---|
| Modules and key files, data flow, threads and locks, debugging, dependencies, manual tests | `docs/dev/architecture.md` |
| `config.h` settings, ingest robustness knobs, realtime scheduling | `docs/dev/configuration.md` |
| Lag servo, phase calibration, retune timing, calibration hold, why phase-only, fixed IF VGA, calibration buttons | `docs/dev/calibration.md` |
| Drag retunes (fast path), failed-retune replies, measurements | `docs/dev/drag-retunes.md` |
| Operating modes (coherent / wideband scan / independent / sweep), generic RTL-SDR mode | `docs/dev/operating-modes.md` |
| Coherence-loss detection and recovery | `docs/dev/coherence-recovery.md` |
| `--kerberos`, `--kerberos_sw`, `--ext_noise` | `docs/dev/kerberos-and-ext-noise.md` |
| `--wideband` downconverter (moRFeus LO, mixer sides, RF switches) | `docs/dev/wideband-variant.md` |
| FFT (pffft) | `docs/dev/fft-pffft.md` |
| The web page (8070): layout, look (follows the client's palette and text rules), the calibration chip, page tests | `docs/dev/web-ui.md` |
| The librtlsdr fork, Windows USB behaviour | `../docs/dev/librtlsdr-fork.md`, `../docs/dev/windows.md` |
| 8091 / 8092 wire protocols | `../gr-krakensdr_v2/docs/heimdall_v2_data_protocol.md`, `..._control_protocol.md` |

## Build

```bash
make            # also clones the pinned uWebSockets and builds ../librtlsdr's static lib if missing
make run | status | debug | clean | rebuild | distclean | deps | deps-fedora | deps-arch
```

`make` also brings a `../librtlsdr` clone that lacks the newest fork feature
heimdall uses (`RTLSDR_FEATURE_MARK`) up to the fork's latest - softly, once
per HEAD or week (`../scripts/librtlsdr-update.sh`); move the mark (and the
Dockerfile's `LIBRTLSDR_COMMIT`) when heimdall starts using a newer fork
feature (`../docs/dev/librtlsdr-fork.md`, *Keeping the clone current*).

CMake works too (`mkdir build && cd build && cmake .. && make -j3`) once
`make check-uws` has fetched uWebSockets and `../librtlsdr/build/src/librtlsdr.a`
exists. `index.html` sits in `heimdall_v2/` (not `src/web/`) and is read at
startup by `html_loader.cpp`.

## Where things are

- `src/core/`: `types.hpp` (state enums, `CorrelationResult`,
  `PhaseCompensationData`, `ChannelCompensation`, `OperatingMode`),
  `config.hpp` (wraps `config.h`; `kerberos_manual_cal_only()`,
  `external_noise_mode`, `generic_rtlsdr()`), `buffer_pool.hpp`, `atomic_complex.hpp`,
  `logging.hpp` (`LOG_I/W/E`), `utils` (`set_thread_realtime()`,
  `lock_process_memory()`), and the
  copies shared with kraken_doa (`net_compat.hpp`, `platform.*`,
  `fs_compat.*`, `host_check.hpp`, `log_sanitize.hpp`).
- `src/sdr/`: `sdr_device.cpp` (L1 buffers, the RTL callback), `sdr_init.cpp`
  (enumeration by serial - by USB index in generic RTL-SDR mode,
  `update_sdr_settings()`,
  `set_bias_tee_all_devices()`, `set_operating_mode()`,
  `wideband_retune_rf()`), `for_each_tuner.hpp`, `sdr_pipeline.cpp` (drain,
  conversion worker, `signal_coherence_lost()`), `pipeline_control.cpp`
  (thread lifecycle, `reconfigure_num_elements()`), `downconverter.cpp`,
  `kerberos_gpio.cpp`, `sweep.cpp` (sweep mode: the plan, the hop thread,
  its status).
- `src/dsp/`: `fft_plan.cpp` (`FftPlan`, `FftPool`), `correlation.cpp`
  (`process_correlations()`, Gaussian peak interpolation, the 8070
  correlation message), `compensation.cpp` (lag / phase state machines,
  coherence watchdog, `recover_coherence()`, calibration hold, KerberosSDR
  states).
- `src/net/`: `tcp_data_server.cpp` (8091, header flags),
  `tcp_control_server.cpp` (8092, `handle_command()`, status JSON at 2 Hz),
  `rtl_tcp_server.cpp` (1234). `src/web/web_server.cpp`: 8070.

Threads: one USB reader per dongle and the sample drain (SCHED_RR when the
process may; macOS has a single priority scale, so `set_thread_realtime`
maps `RT_PRIO_*` above normal threads there - below them the RTL2832 drops
packets), the conversion worker and its helpers `convert1`.. (normal
priority), the correlation
processor, one compensation thread per non-reference channel, the coherence
watchdog, the status broadcaster, the TCP servers, and the uWS loop on the
main thread.

## Invariants

Coherence
- The N-th sample set from every dongle must be the same instant. Drop data
  only as whole aligned sets (at L2-raw), never one device's buffer: a
  per-device drop shifts that channel by a full packet, which no
  compensation can represent. When the callback or the drain can't keep up
  (L1 overflow, pool exhaustion, a stuck device), call
  `signal_coherence_lost()` and let the watchdog recover. The one exception
  is sweep mode's gate, which drops per dongle (pairing doesn't matter
  there); leaving sweep for coherent re-pairs with
  `clear_l1_buffer_paired()`.
- The RTL callback is allocation-free (`BufferPool::try_acquire`).
- The queue size counters (`l1_buffer_size`, `l2_buffer_size`,
  `l2_raw_buffer_size`) change only by matched `fetch_add` / `fetch_sub`.
  Never `store(0)`: it races the producers and a later `fetch_sub`
  underflows to `SIZE_MAX`, wedging the fullness checks.
- Flushes go through the existing paths: the drain serves L1 flushes
  (`clear_l1_buffer()`, `flush_l1_now()` at a quiet point), and
  `flush_downstream()` bumps `l2_flush_epoch` under `l2_flush_mutex`, which
  the conversion worker re-checks before it broadcasts or pushes a set.
- The conversion worker handles sets in order (its FIR tails depend on
  it): a set's channels run on a small fork-join pool (`ConvertPool`, the
  worker plus helpers `convert1`.. - `CONVERT_THREADS` /
  `HEIMDALL_CONVERT_THREADS`), each channel on one thread, joined before the
  next set is dequeued; per-channel scratch is `thread_local`. A channel is
  converted in blocks (`CONVERT_BLOCK`, `convblk::convert`), every stage
  reading its history from in front of the block - the output must not
  depend on the block size (`tools/convert_blocks/convert_blocks_test.cpp`). All at normal
  priority on purpose (realtime would priority-invert its malloc / mutex
  use). Set-wide state is read once per set (`SetConversionState`). Compensation vector elements are
  `AtomicComplex` (one 64-bit atomic), so the hot loop never reads a torn
  value.
- The `devices` vector never changes shape after startup (one `SDRDevice`
  per expected serial; inactive channels have `dev == nullptr`). On an
  element-count change, clear and re-initialise the per-channel
  `correlation_result` maps under `data_mutex`; stale entries overflow the
  correlation message (heap corruption).

Calibration
- Calibration advances only while the noise source is on
  (`bias_tee_enabled`); parked states idle the machines by turning the FFT
  off.
- The noise source is switched only through `set_bias_tee_all_devices()`:
  the downconverter's RF switches, the `--kerberos_sw` GPIOs, `--ext_noise`
  and `finish_fast_retunes()` all hook in there. A new calibration entry
  point that skips it (noise already on) must call `finish_fast_retunes()`
  itself.
- Every "calibration stands down" check is `operating_mode != COHERENT`.
  `kerberos_manual_cal_only()` guards every automatic noise-on path - plain
  `--kerberos` must never calibrate on its own.
- Generic RTL-SDR mode (`generic_rtlsdr()`, no KrakenSDR attached; chosen
  once at startup): INDEPENDENT before any thread starts, coherent mode and
  every calibration refused, and NO GPIO write ever (GPIO0 is a generic
  dongle's antenna bias tee) - a new noise-source, GPIO or calibration path
  must check it. Dongles are opened once by USB index (serials repeat):
  never re-resolve one by serial. N may be 1. Gated entirely on the flag, so
  a KrakenSDR start is unchanged.
- A retune / gain / mixer-side / ring change goes through
  `update_sdr_settings()` and the cooldown (`STABILITY_DELAY_MS` 3 s, a
  debounce kept on purpose) -> noise on -> `NOISE_SETTLE_MS` -> snapshots ->
  verify, phase only - but a channel whose lag reads > 1 sample during it is
  re-acquired by the servo (`check_lag_during_phase_recal`; with no correlation peak at all - a packet
  off - it raises a coherence loss instead: the recovery's flush re-pairs). A change during a recovery restarts its phase stage; the discrete
  scanner defers calibration (`scanner_cal_deferred`); `hold_calibration` is
  a lease, and a coherence recovery is never held.
- The lag servo writes only the sample-clock register
  (`rtlsdr_set_sample_freq_correction_f`). The old PLL "bursts"
  (`rtlsdr_set_freq_correction`) were removed for measured reasons
  (`docs/dev/calibration.md`); don't bring them back.
- The per-bin EQ (on by default, `per_bin_cal`) is re-measured by every
  phase calibration (MEASURING_PER_BIN), and after it the phasor is
  re-measured on the equalized stream (`fold_after_eq`). So the
  compensation vector belongs to the EQ it was measured with: turning the
  EQ off recalibrates, and a path that drops the EQ (`ready` false) must
  recalibrate or mark `--kerberos` STALE - except putting the same taps back
  at the same tuning (`docs/dev/calibration.md` *The per-bin EQ in the
  product*).

Hardware and replies
- `init_rtlsdr_device()` fails a channel whose sample rate, centre frequency
  or buffer hold / reset can't be set (a mistuned dongle breaks coherence);
  other setup calls only warn.
- Never `rtlsdr_reset_buffer()` with transfers queued: it STALLs them and the
  stream dies (stream start: `docs/dev/calibration.md` *Stream start*).
- Tune through `for_each_tuner`: one by one on Windows (parallel control
  transfers time out there), parallel threads on Linux - each thread touches
  only its own handle and result slot, and the shared atomics are written
  only under `device_io_mutex`.
- A failed retune or gain change replies an error carrying the previous
  value (`SdrUpdateResult`); the bool `update_sdr_settings()` returns means
  "hardware written, recalibrate".
- 8092: `TCP_NODELAY` on every platform, no auth but it hangs up on HTTP
  requests, and only `get_status` and `set_station_identity` are answered
  during an element-count change. 8091 / 1234 stream bulk data and keep
  Nagle. Commands are matched by substring, except `set_station_identity`:
  parsed as JSON and checked first, because its callsign is free text that
  may be a command word ("restart"). A new command carrying free text must
  be dispatched the same way.
- Downconverter HID reports are exactly 17 bytes with a leading 0
  report-id; a malformed frame wedges the moRFeus until a power cycle.
  High-side injection is undone by negating Q in the conversion loop.
- Sweep mode (`sweep.cpp`): a packet with the 8091 `retuning_in_progress` = 0
  holds only samples taken at the header's per-channel frequencies, after
  the settle - clients build on it. The flag goes on before a tuner moves,
  a tuner's frequency is stored only once it took it, the header reads the
  frequencies before the flag, and the flag is cleared only after the gate
  (`sweep_gate_l1`: every dongle's packets that can hold a sample from
  before retune end + settle are dropped, judged by that stream's
  earliest-arrival line - every kept sample is from that instant minus the
  fastest USB delivery or later) and the downstream flush (under
  `settings_mutex`). A silent dongle keeps the flag at 1 (status
  `stalled_tuners`). The guarantee says nothing of contiguity: a hop's
  flush and gate drop samples of EVERY channel, also of a tuner that does
  not move, and a hop shorter than a packet sends no flagged packet - a
  client that needs contiguous samples across packets must also watch the
  header's `frequency_change_counter` (`docs/dev/operating-modes.md`,
  *What the guarantee does NOT say*). No output per hop; its flushes are quiet and never
  count as coherence losses. Hops use the fast tune call; the tuners are
  finished (`rtlsdr_finish_tune`) whenever the sweep stops moving them,
  before any calibration. The guarantee covers the header's per-channel
  GAIN too: with a gain table (`set_sweep_gains`, gain by region;
  `docs/dev/operating-modes.md`) a hop's gain is written with its retune,
  stored only once the tuner took it, and every tuner is back at the
  common gain before the mode is left; the lag FIR's tail is reset at a
  flush (it carried the hop before's last samples into the next packet's
  first ones - 3 with the 8-tap filter of the time, 7 with today's 16).
  A client's look (`set_sweep_look`: Signal ID's 0.5 s snapshot) only
  lengthens ONE dwell of one round - no retune, flush or flag of its own,
  one request at a time, dropped with the plan, never saved
  (`docs/dev/operating-modes.md`, *Looks on a held round*).
- The fork's retunes no longer shift a stream (`RTLSDR_NO_STREAM_SLIP`: a
  USB control IN of 3, 7, 11 ... bytes made the RTL2832U drop 2 samples -
  `../docs/dev/librtlsdr-fork.md`). With an older library heimdall still
  re-acquires every lag after unequal retunes; don't add a control read of
  such a length anywhere while streaming.

Persistence (`heimdall_settings.conf`)
- The last user tuning (frequency, gain) is saved after 10 s unchanged and
  restored before the dongles open; scanner and sweep hops are not saved.
  The operating mode, per-tuner tuning (`settings::note_mode`) and sweep
  mode's plan (`settings::note_sweep`; not its run / pause) are saved.
  An element count is saved only when chosen at runtime
  (`persisted_num_elements`), never from `-n` or `--kerberos`.
  The station identity kraken_doa sends (`station_callsign` /
  `station_color`) is saved when it changes (`core/station_identity.*`;
  `../docs/dev/station-identity.md`).

Performance
- Flags `-O3 -fno-math-errno -fcx-fortran-rules`, no fast-math (on macOS
  the force-included `mac/fast_complex.h` replaces `-fcx-fortran-rules`;
  see `../docs/dev/macos.md`). For array
  magnitudes use `std::sqrt(std::norm(z))` or compare norms: `std::abs` of a
  complex is a `hypotf` call per element.
- pffft: forward transforms in place, one scratch buffer per thread
  (`thread_work()`), `CORRELATION_SIZE` a power of two. Keep
  `external/pffft` identical to kraken_doa's; it needs
  `-DPFFFT_ENABLE_NEON` on ARM or it silently builds scalar code.

## Adding things

- A control command: `src/net/tcp_control_server.cpp` `handle_command()`;
  document it in `README.md` and the gr protocol doc; test with
  `echo '{"command":"..."}' | nc localhost 8092`. New state belongs in the
  8092 status JSON and the web STATE message.
- A web feature: `src/web/web_server.cpp`, plus `index.html` (read once at
  startup: restart heimdall to see an edit, no rebuild). The page follows
  the client's palette and text rules - colours only as `var(--token)`, no
  explanations on the controls (a `?` tip instead), no emoji, no browser
  `confirm` / `alert` / `prompt` - the page's `uiConfirm` / `uiAlert`
  (`docs/dev/web-ui.md`).
- A module: add its sources to the Makefile (`SOURCES`, the build dirs) and
  `CMakeLists.txt`, and keep the dependency order of the root file.

## Checking a change

There is no automated test suite. On hardware: every channel reaches
CONVERGED within ~25-30 s, Check Calibration (`check_calibration`) reports
|lag| 0 and |phase| < 1 deg, and `coherence_events` in the status JSON stays
0 (and `lag_no_peak` empty) across retunes, gain changes and element-count
changes. Hardware
measurements are made by scripts that drive 8092 and read the 8091 headers.
