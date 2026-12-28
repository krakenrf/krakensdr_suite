# heimdall_v2/CLAUDE.md

heimdall: the C++20 server that keeps the RTL-SDR dongles sample-coherent
(lag servo + phase calibration on the noise source) and streams compensated
IQ on 8091, with JSON control on 8092, RTL-TCP on 1234 and a web UI on
8070. `../CLAUDE.md` applies too. Read the file for the area you change:

| Area | Read |
|---|---|
| Modules, data flow, threads and locks, debugging, manual tests | `docs/dev/architecture.md` |
| `config.h` settings, ingest knobs, realtime scheduling | `docs/dev/configuration.md` |
| Lag servo, phase calibration, retune timing, calibration hold, per-bin EQ, IF VGA | `docs/dev/calibration.md` |
| Drag retunes (fast path), failed-retune replies | `docs/dev/drag-retunes.md` |
| Operating modes (incl. sweep, generic RTL-SDR) | `docs/dev/operating-modes.md` |
| Coherence-loss detection and recovery | `docs/dev/coherence-recovery.md` |
| Manual calibration mode (`calibration_mode` manual: the user's steps, set over 8092 by kraken_doa's Educational mode; never saved) | `docs/dev/manual-calibration.md` |
| `--kerberos`, `--kerberos_sw`, `--ext_noise`; `--wideband` | `docs/dev/kerberos-and-ext-noise.md`, `docs/dev/wideband-variant.md` |
| FFT (pffft); the 8070 page | `docs/dev/fft-pffft.md`, `docs/dev/web-ui.md` |
| librtlsdr fork, Windows USB; wire protocols | `../docs/dev/librtlsdr-fork.md`, `../docs/dev/windows.md`; `../gr-krakensdr_v2/docs/` |

## Build

```bash
make            # also clones pinned uWebSockets and builds ../librtlsdr's static lib if missing
make run | status | debug | clean | rebuild | distclean | deps | deps-fedora | deps-arch
```

`make` softly fast-forwards a `../librtlsdr` clone lacking
`RTLSDR_FEATURE_MARK`; move that mark (and the Dockerfile's
`LIBRTLSDR_COMMIT`) when heimdall starts using a newer fork feature. CMake
works once `make check-uws` has run and `../librtlsdr/build/src/librtlsdr.a`
exists. `index.html` sits in `heimdall_v2/`, read at startup by
`html_loader.cpp`.

## Where things are

- `src/core/`: `types.hpp` (state enums, `CorrelationResult`,
  `ChannelCompensation`, `OperatingMode`), `config.hpp` (wraps `config.h`;
  `kerberos_manual_cal_only()`, `manual_cal_only()`, `external_noise_mode`,
  `generic_rtlsdr()`),
  `buffer_pool.hpp`, `atomic_complex.hpp`, `logging.hpp` (`LOG_I/W/E`),
  `utils` (`set_thread_realtime()`), the copies shared with kraken_doa.
- `src/sdr/`: `sdr_device.cpp` (L1, RTL callback), `sdr_init.cpp`
  (enumeration, `update_sdr_settings()`, `set_bias_tee_all_devices()`,
  `set_operating_mode()`, `wideband_retune_rf()`), `for_each_tuner.hpp`,
  `sdr_pipeline.cpp` (drain, conversion worker, `signal_coherence_lost()`),
  `pipeline_control.cpp` (threads, `reconfigure_num_elements()`),
  `downconverter.cpp`, `kerberos_gpio.cpp`, `sweep.cpp`.
- `src/dsp/`: `fft_plan.cpp`, `correlation.cpp` (`process_correlations()`),
  `compensation.cpp` (lag / phase state machines, coherence watchdog,
  `recover_coherence()`, calibration hold), `manual_calibration.cpp` (the
  manual calibration mode's steps and gates; the KerberosSDR / manual
  uncalibrated state).
- `src/net/`: `tcp_data_server.cpp` (8091), `tcp_control_server.cpp`
  (8092, `handle_command()`, status JSON at 2 Hz), `rtl_tcp_server.cpp`.
  `src/web/web_server.cpp`: 8070.

Threads: one USB reader per dongle and the sample drain (realtime; on macOS
`RT_PRIO_*` maps above normal threads, or the RTL2832 drops packets); the
conversion worker and helpers `convert1`.. (normal priority); correlation;
one compensation thread per non-reference channel; watchdog; status; TCP
servers; the uWS loop on the main thread.

## Invariants

Coherence
- The N-th sample set from every dongle is the same instant. Drop only
  whole aligned sets (at L2-raw), never one device's buffer. Every set
  handed to the worker keeps its `RawSet::seq`: a hole in it is what the
  8091 header tells clients (`phase_state` bits 16-31). When the
  callback or drain can't keep up, call `signal_coherence_lost()` and let
  the watchdog recover. Exception: sweep mode's gate drops per dongle;
  leaving sweep re-pairs with `clear_l1_buffer_paired()`.
- The RTL callback is allocation-free (`BufferPool::try_acquire`).
- Queue size counters (`l1_buffer_size`, `l2_buffer_size`,
  `l2_raw_buffer_size`) change only by matched `fetch_add` / `fetch_sub`;
  never `store(0)` (a later `fetch_sub` underflows to `SIZE_MAX`).
- Flush through the existing paths: the drain serves L1 flushes
  (`clear_l1_buffer()`, `flush_l1_now()`); `flush_downstream()` bumps
  `l2_flush_epoch` under `l2_flush_mutex`, re-checked by the conversion
  worker before it broadcasts.
- The conversion worker handles sets in order (FIR tails): a set's
  channels run on `ConvertPool`, one thread per channel, joined before the
  next set; scratch is `thread_local`; normal priority on purpose
  (realtime would priority-invert malloc / mutexes), raised only in bursts
  while sets pile up (`CatchUp`, `kraken_doa_v2/docs/dev/load-saving.md`). Block conversion
  (`CONVERT_BLOCK`) must not change the output
  (`tools/convert_blocks/convert_blocks_test.cpp`). Set-wide state is read
  once per set (`SetConversionState`); compensation elements are
  `AtomicComplex` (no torn reads).
- The `devices` vector never changes shape after startup (inactive
  channels have `dev == nullptr`). On an element-count change, clear and
  re-initialise the per-channel `correlation_result` maps under
  `data_mutex` (stale entries overflow the correlation message).

Calibration
- Calibration advances only while the noise source is on
  (`bias_tee_enabled`); parked states turn the FFT off.
- The noise source is switched only through `set_bias_tee_all_devices()`
  (downconverter RF switches, `--kerberos_sw` GPIOs, `--ext_noise`,
  `finish_fast_retunes()` hook in there). An entry point that skips it
  (noise already on) must call `finish_fast_retunes()` itself.
- "Calibration stands down" is `operating_mode != COHERENT`.
  `manual_cal_only()` (plain `--kerberos` or calibration mode manual)
  guards every automatic noise-on and recalibration path; a new automatic
  calibration trigger must test it. In manual mode the lag servo and the
  phase machine advance only inside a user's step (the gates in
  `manual_calibration.hpp`), also with the noise source and FFT on
  (`docs/dev/manual-calibration.md`).
- Generic RTL-SDR mode (`generic_rtlsdr()`, chosen once at startup):
  INDEPENDENT before any thread starts, no coherent mode or calibration, NO
  GPIO write ever - a new noise-source, GPIO or calibration path must check
  it. Dongles are opened once by USB index: never re-resolve by serial. N
  may be 1.
- A retune / gain / mixer-side / ring change goes through
  `update_sdr_settings()` and the cooldown (`STABILITY_DELAY_MS` 3 s, kept
  on purpose) -> noise on -> `NOISE_SETTLE_MS` -> phase-only recal; a
  channel whose lag reads > 1 sample is re-acquired by the servo
  (`check_lag_during_phase_recal`; no peak at all raises a coherence loss).
  A change during a recovery restarts its phase stage
  (`docs/dev/coherence-recovery.md`). The discrete scanner defers calibration (`scanner_cal_deferred`);
  `hold_calibration` is a lease; a coherence recovery is never held.
- The lag servo writes only the sample-clock register. The old PLL
  "bursts" (`rtlsdr_set_freq_correction`) were removed for measured
  reasons; don't bring them back.
- The compensation vector belongs to the per-bin EQ it was measured with
  (`per_bin_cal`, `fold_after_eq`): turning the EQ off recalibrates, and a
  path that drops the EQ must recalibrate or mark the manual calibration STALE -
  except restoring the same taps at the same tuning.

Hardware and replies
- `init_rtlsdr_device()` fails a channel whose sample rate, centre
  frequency or buffer hold / reset can't be set; other setup calls only warn.
- Never `rtlsdr_reset_buffer()` with transfers queued (they STALL and the
  stream dies).
- Tune through `for_each_tuner`: serial on Windows, parallel on Linux (each
  thread touches only its own handle and result slot; shared atomics only
  under `device_io_mutex`).
- A failed retune or gain change replies an error with the previous value
  (`SdrUpdateResult`); `update_sdr_settings()`'s bool means "hardware
  written, recalibrate".
- 8092: `TCP_NODELAY`, hangs up on HTTP; only `get_status` and
  `set_station_identity` are answered during an element-count change.
  Commands match by substring on the compacted command (`compact_json`:
  whitespace outside strings removed, so `"mode": "coherent"` works), except `set_station_identity` (parsed as
  JSON first: its callsign is free text) - dispatch any new free-text
  command the same way. 8091 / 1234 keep Nagle,
  except a shared-memory client's 8091 connection.
- A kraken_doa on this machine reads the samples from its ring
  (`core/iq_shm`, shared copy); every other 8091 client gets whole TCP packets.
  Never write a slot the client isn't done with (`docs/dev/architecture.md`
  *Shared memory to kraken_doa*)
- Downconverter HID reports are exactly 17 bytes with a leading 0
  report-id (a malformed frame wedges the moRFeus until a power cycle).
  High-side injection is undone by negating Q in the conversion loop.
- Sweep mode (`sweep.cpp`): a packet with `retuning_in_progress` = 0 holds
  only samples taken at the header's per-channel frequencies and gains,
  after the settle - clients build on it. Flag on before a tuner moves;
  frequency / gain stored only once the tuner took it; flag cleared only
  after the gate (`sweep_gate_l1`) and the downstream flush. Hop flushes are
  never coherence losses; tuners are finished (`rtlsdr_finish_tune`) and
  back at the common gain before calibration or leaving the mode. The
  guarantee does NOT promise contiguity across packets: a hop's flush and
  gate drop samples of every channel, also of a tuner that stays, and a
  hop shorter than a packet sends no flagged packet - a client that needs
  contiguous samples also watches `frequency_change_counter`. A client's
  look (`set_sweep_look`: Signal ID's 0.5 s snapshot) only lengthens ONE
  dwell of one round, one request at a time, never saved. Details:
  `docs/dev/operating-modes.md`.
- Don't add a USB control read of 3, 7, 11 ... bytes while streaming (it
  made the RTL2832U drop 2 samples; `RTLSDR_NO_STREAM_SLIP`).

Persistence (`heimdall_settings.conf`)
- The last user tuning is saved after 10 s unchanged and restored before
  the dongles open; scanner and sweep hops are not saved. Also saved: the
  operating mode and per-tuner tuning (`settings::note_mode`), the sweep
  plan (`settings::note_sweep`, not run / pause), the station identity
  (`station_callsign` / `station_color`) and an element count only when
  chosen at runtime (`persisted_num_elements`, never from `-n` /
  `--kerberos`).

Performance
- For array magnitudes use `std::sqrt(std::norm(z))` or compare norms
  (`std::abs` of a complex is a `hypotf` call).
- pffft: forward transforms in place, one scratch buffer per thread
  (`thread_work()`), `CORRELATION_SIZE` a power of two; needs
  `-DPFFFT_ENABLE_NEON` on ARM or it silently builds scalar code.

## Adding things

- A control command: `handle_command()` in `src/net/tcp_control_server.cpp`;
  document it in `README.md` and the gr protocol doc; new state goes in the
  8092 status JSON and the web STATE message.
- A web feature: `src/web/web_server.cpp` + `index.html` (restart heimdall
  to see an edit). The page follows the client's rules: colours only as
  `var(--token)`, no explanations on controls (a `?` tip), no emoji,
  `uiConfirm` / `uiAlert` instead of browser dialogs (`docs/dev/web-ui.md`).
- A module: add its sources to the Makefile and `CMakeLists.txt`, keeping
  the root file's dependency order.

## Checking a change

`tests/run.py -k heimdall` runs the real heimdall on simulated dongles
(`tests/rig/README.md` says what they don't model). On hardware: every channel CONVERGED within ~25-30 s,
Check Calibration (`check_calibration`) reports |lag| 0 and |phase| < 1 deg,
and `coherence_events` stays 0 (`lag_no_peak` empty) across retunes, gain
and element-count changes. Measurements: scripts that drive 8092 and read
the 8091 headers.
