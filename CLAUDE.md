# CLAUDE.md

KrakenSDR suite: a coherent multi-channel RTL-SDR receiver (heimdall) and a
direction-finding / decoding client (kraken_doa) for the 5-channel KrakenSDR,
the 4-channel KerberosSDR and the KrakenSDR Wideband downconverter. Main
target: Raspberry Pi 4/5 (aarch64, NEON); also x86_64 Linux, Windows 10/11
(MSYS2 UCRT64) and macOS.

This file holds what every session needs; read the file for the area you
are changing. The docs record measurements and decisions; when they
disagree with the code, the code wins.

| Area | Read |
|---|---|
| heimdall: rules, invariants, then internals | `heimdall_v2/CLAUDE.md`, then `heimdall_v2/docs/dev/` |
| kraken_doa: rules, command path, testing, the feature topic index | `kraken_doa_v2/CLAUDE.md`, then `kraken_doa_v2/docs/dev/<topic>.md` |
| Decoder plugins (writing, testing, licensing) | `kraken_doa_v2/plugins/SDK.md`, `kraken_doa_v2/plugins/<id>/README.md` |
| run.sh / install.sh, Docker, logging, network checks, git secret guards | `docs/dev/run-and-deploy.md` |
| SD card image, Windows package, GitHub releases | `docs/dev/release.md`, `pi-image/README.md` |
| Windows port; the librtlsdr fork | `docs/dev/windows.md`, `docs/dev/librtlsdr-fork.md` |
| macOS port; compiler flags | `docs/dev/macos.md`, `docs/dev/compiler-flags.md` |
| Licences, audits, clean-room rewrites, contribution terms | `docs/dev/licensing.md`, `LICENSE`, `CONTRIBUTING.md` |
| Long-form suite overview | `docs/dev/suite-reference.md` |
| The line plots of both pages (KPlot) | `docs/dev/kplot.md` |
| Version indicator; station identity (both apps) | `docs/dev/version.md`, `docs/dev/station-identity.md` |
| 8091 data / 8092 control wire protocols | `gr-krakensdr_v2/docs/heimdall_v2_data_protocol.md`, `..._control_protocol.md` |
| Regression tests: running them, writing a suite, the other systems' builds | `tests/README.md` |
| User docs | `README.md`, `DOCKER.md`, `WINDOWS.md` |

## Layout

```
heimdall_v2/      server (C++20): dongles -> coherent, phase-compensated IQ
  src/{core,sdr,dsp,net,web}/   config.h   index.html (web UI, read once at startup)
kraken_doa_v2/    client: spectrum, VFOs, audio, DoA, decoders, map, recorder, AI assistant
  src/  include/config.hpp  kraken_doa.html (web UI, read per request)
  plugins/<id>/ (decoders, each its own executable)  plugins/lib/ (libkrakendig.a)  plugins/sdk/ (MIT)
gr-krakensdr_v2/  GNU Radio source for heimdall's stream
librtlsdr/        krakenrf/librtlsdr checkout (gitignored; built by make / install.sh)
windows/          MSYS2 setup, build.sh, package.sh, krakensdr.cpp (the launcher)
pi-image/         SD card image for the Pi 4 / 5 (pi-gen stage)
tests/            regression tests (tests/run.py); tests/rig = heimdall on simulated dongles
docker/ scripts/ .githooks/ .github/   install.sh run.sh Dockerfile docker-compose.yml
```

heimdall modules stay acyclic: `core` <- `sdr` <- `dsp`, `net` <- `web`.

## Build and run

```bash
./install.sh         # deps, librtlsdr fork, both apps, plugins; WHISPER=1 adds Voice to Text
./run.sh [-w|--wideband] [--kerberos|--kerberos_sw] [--ext_noise]  # tmux split; NO_TMUX=1 = headless
./run.sh stop
make -C heimdall_v2   [run|clean|rebuild|distclean|status|deps]
make -C kraken_doa_v2 [run|clean|rebuild|distclean|status|debug|whisper]   # + liquid-dsp + plugins
make -C kraken_doa_v2/plugins PLUGIN=<id>
build_windows.bat   run.bat   windows/package.sh
```

- At most `-j3` on a Pi (more can crash it). install.sh / run.sh's
  autobuild default to cores - 1, capped by RAM (so 1-3 on a Pi); on a PC
  use `make -j$(($(nproc)-1))`. Plugins compile one object per `.cpp`.
- Web UIs need no rebuild: kraken_doa reads its page per request (refresh);
  heimdall reads `index.html` at startup (restart heimdall).
- Builds use `-march=native` / `-mcpu=native`: build on the machine that
  runs it (a Pi 5 build dies on a Pi 4; an untracked `.kraken_cpu` names
  another aarch64 CPU, for the SD card image). Flags stamps (`build/.flags`,
  `obj/.flags`, `plugins/lib/build/.flags`) rebuild on a flags change.
- Bring-up: heimdall reaches CONVERGED ~25-30 s after start (UI
  http://localhost:8070), then kraken_doa serves https://localhost:8080.
  `echo '{"command":"get_status"}' | nc localhost 8092` prints heimdall's status.

## Ports

| Port | App | Use |
|---|---|---|
| 8070 | heimdall | web UI (HTTP + WebSocket) |
| 8091 | heimdall | multi-channel IQ; header carries channel count, frequency, phase state (a kraken_doa on the same machine gets the samples through shared memory, `KRAKEN_IQ_SHM=0` = off) |
| 8092 | heimdall | JSON control; no auth, hangs up on HTTP requests |
| 1234 | heimdall | RTL-TCP read-only tap (busy port not fatal) |
| 8080 | kraken_doa | web UI (HTTPS + WSS); UDP: WebRTC, for pages set to it |
| 8081 | kraken_doa | plain-HTTP DoA page for the Android app |
| 8079 | kraken_doa | AI assistant's MCP server, 127.0.0.1, bearer token per run |
| 8021 | kraken_doa | optional local web-mapper broadcast |

## How it works

**heimdall**: per-dongle RTL-SDR callbacks (realtime) -> L1 buffers
(allocation-free; overflow = coherence loss, never a silent drop) -> sample
drain -> L2-raw -> conversion worker (uint8 -> phase-compensated samples,
broadcast on 8091) -> correlation processor (pffft, lag servo, phase
calibration). A coherence watchdog flushes and recalibrates after a desync.
The internal noise source is switched only through
`set_bias_tee_all_devices()` (`heimdall_v2/src/sdr/sdr_init.cpp`); every
hardware variant hooks in there.

Calibration decisions, settled by measurement (don't reopen without new
measurements; `heimdall_v2/docs/dev/calibration.md`):
- Lag: proportional servo on the sample-clock register only
  (`rtlsdr_set_sample_freq_correction_f`), MEASURING -> SERVOING ->
  CONVERGED (+-0.02 samples).
- Phase: phase-only, one unit phasor per channel from the dominant
  eigenvector of the noise-source covariance.
- Band edges: 12-tap per-bin EQ per channel (on by default), fitted to the
  noise source; the phasor is then re-measured on the equalized stream.
- Gain is measured, not corrected (noise source compresses the front end).
- The R820T IF VGA step is fixed (8 manual gain, 11 tuner AGC); it shifts
  phase per dongle, so calibration and operation use the same step.

**Element count**: `NUM_DEVICES` (8) is only a ceiling. N comes from `-n`,
else the saved `num_elements`, else the attached serials "1000".."1007";
`--kerberos` defaults to 4. A runtime change reopens the first N and
recalibrates (rolls back on failure). Clients follow the 8091 header's
channel count (`MAX_CHANNELS` / `DOA_NUM_ELEMENTS` = 8 are ceilings).

**kraken_doa**: TCP client (8091) -> uint8 to complex (a plain loop the
compiler vectorizes; beats hand-written NEON - keep it) -> one
`SharedDecimator` pass for all VFOs per antenna -> spectrum, audio (Opus),
MUSIC DoA / beamformer, decoder plugins (child processes), map, recorder ->
uWebSockets on 8080. Every control command goes through
`ControlHandler::handle_websocket_message` / `apply_command` on the uWS
loop thread only; from other threads post with `loop->defer`.

**8091 phase-state field**: low byte = calibration state; flags above it
(0x100 KerberosSDR manual, 0x200 calibration stale, 0x400 wideband scan,
0x800 independent, 0x1000 generic RTL-SDRs, 0x2000 sweep - sent with 0x800,
0x4000 manual calibration mode - never with 0x100, 0x8000 heimdall is behind); bits 16-31 = whole sets
missing right before this packet (L2-raw drops, flushes, a slow client; told
once). Every consumer masks the low byte.

## Modes and hardware variants

- **Operating modes**: coherent (calibration, DoA, beamforming), wideband
  scan (tuners side by side, one stitched spectrum), independent (each tuner
  its own frequency / gain / pane, no calibration), sweep (tuners hop a
  range: one wide spectrum, nothing demodulated; gain by region; Signal ID
  looks by 0.5 s holds of one round, `set_sweep_look`;
  `kraken_doa_v2/docs/dev/sweep-mode.md` holds the wire contract). The
  client follows heimdall's mode from the header flags and parks DoA outside
  coherent mode. kraken_doa's **Educational** mode is not a heimdall mode:
  Coherent with the receiver's `EDU_DOA` on, the page reduced to the array
  and DoA (`kraken_doa_v2/docs/dev/educational-doa.md`).
- **`--wideband` / `-w`** (Wideband downconverter): tuners stay at the
  1268 MHz IF, a retune reprograms the shared moRFeus LO
  (`wideband_retune_rf()`); user-facing frequency is always the true RF,
  `uint64_t` end to end. The `WB_*` constants in `heimdall_v2/config.h` and
  `kraken_doa_v2/include/config.hpp` must match. Not wideband scan mode
  (refused with this variant).
- **`--kerberos`** (no noise-source switch): never calibrates on its own -
  only the web UI's Full Recalibration; a retune marks calibration STALE.
  **`--kerberos_sw`**: antenna switches on Pi GPIO 23/24 restore automatic
  calibration (falls back to manual).
- **Manual calibration mode** (`calibration_mode` manual; any KrakenSDR
  variant; never saved - heimdall starts automatic): the same
  no-automatic-calibration rules, the user runs each step (noise source,
  sample sync, phase, apply / clear) over 8092 - from kraken_doa's
  Educational mode (the Calibration lab; leaving the mode returns heimdall
  to auto), 8070 has no manual controls; `manual_cal_only()` is the guard
  (`heimdall_v2/docs/dev/manual-calibration.md`).
- **`--ext_noise`**: an add-on array's noise source on the CH0 bias tee
  (GPIO1) replaces GPIO0; refused with `--wideband` / `--kerberos*`.
- **Generic RTL-SDRs** (fewer than 2 KrakenSDR / KerberosSDR serials, no
  `--serials` / variant flag): 1-8 dongles by USB index, independent mode only, no calibration, no
  GPIO write ever (a generic dongle's GPIO0 is its antenna bias tee); flag
  0x1000. `heimdall_v2/docs/dev/operating-modes.md`.
- UCA arrays are wired clockwise; `uca_angle_sign()`
  (`kraken_doa_v2/include/globals.hpp`) is the single chirality choke point.

## Rules

### Portability
- A Windows / macOS change must not alter the Linux build: platform code
  under the Makefiles' `WINDOWS` / `MACOS` and `_WIN32` / `__APPLE__`. Check
  changed files with MinGW (`g++ -fsyntax-only`, Windows flags) and Linux
  glibc (`zig c++ -target x86_64-linux-gnu -c`; zig 0.13's `-fsyntax-only`
  is broken). A Linux regression is the main risk.
- Windows is LLP64: Hz, epoch ms, byte counts, sample counters are
  `int64_t` / `long long` (`llround`, `stoll`, `%lld` / `PRId64`).
- Use the compat layer, not raw POSIX: `net_compat.hpp` `sock_*`,
  `fs_replace`, `platform::` stop handling, `kproc` for child processes.
  `win/posix_compat.h` / `mac/posix_compat.h` are force-included and define
  POSIX names only with their Linux meaning.
- Keep shared copies identical in both apps: `host_check.hpp`,
  `log_sanitize.hpp`, `net_compat.hpp`, `platform.*`, `fs_compat.*`, `iq_shm.*`,
  `version_info.*`, `win/`, `mac/`, `external/pffft/`. Also keep equal:
  `UWS_COMMIT` (both Makefiles + Dockerfile); `WB_*` constants;
  `src/rdf_engine.cpp` and its JS port in kraken_doa.html
  (`kraken_doa_v2/tools/replay_validate.mjs --cpp`); the station identity
  block (`node scripts/check-station-identity.js`); the plots' block
  (`node scripts/check-kplot.js`).

### Numerics
- Never `-Ofast` or `-ffinite-math-only`: they make `std::isfinite` /
  `std::isnan` constants, and NaN means "unknown" (plugin map points, bad
  JSON). kraken_doa: `-O3 -ffast-math -fno-finite-math-only`; heimdall and
  plugins: `-O3 -fno-math-errno -fcx-fortran-rules`. Use `is_finite_value()`.
- macOS (Apple clang has no `-fcx-fortran-rules`): the force-included
  `mac/fast_complex.h` supplies `std::complex` `*`, `*=`, `norm` as
  overloads, not specializations (`docs/dev/macos.md`).

### Runtime files, logging, web security
- Runtime file paths are cwd-relative (Docker runs each app in
  `/data/<app>`). A new served static file also goes into the Dockerfile
  `COPY`, `docker/entrypoint.sh` `link_files` and `.dockerignore`.
- Information to stdout, faults to stderr; non-terminal stdout is discarded
  (`HEIMDALL_VERBOSE_LOG=1` / `KRAKEN_DOA_VERBOSE_LOG=1` keep it). Throttle
  repeatable warnings. No escape codes in log lines (a sanitizer strips
  control characters).
- Both apps check a Host allow-list (`KRAKEN_ALLOWED_HOSTS`) and Origin =
  Host; keep new routes behind them. kraken_doa has an optional API token.

### Decoders
- Every decoder is an out-of-process plugin; kraken_doa has no protocol
  code. Plugins move between receivers as source folders only (no web
  upload or rebuild).
- ID separation: a per-transmitter ID is reported as a talker
  (`kp::Host::talker`) and tested with several transmitters at known
  bearings (`plugins/SDK.md` *ID separation*, `plugins/sdk/tools/uca_scene.py`).
- Each plugin has a debug-playback catalogue (`plugins/<id>/tools/testsignals.json`).

### Licensing (`docs/dev/licensing.md`)
- `kraken_doa_v2/` (incl. `plugins/`, `plugins/lib/`): KrakenSDR Source
  Available Licence. No GPL / AGPL / LGPL code in or linked into it (LGPL
  only as a dynamic system library), and nothing translated from GPL
  projects (rtl_433, dump1090 forks, readsb, rs1729/RS, OP25, osmo-tetra,
  gr-lora*, srsRAN, ...): use those only as documentation of facts and test
  references.
- Exception: a plugin folder with its own `LICENSE` is a separate program
  (`ism` GPL-2.0+, `flarm` GPL-3.0); `plugins/Makefile` builds it without
  `plugins/lib` or kraken_doa headers and fails on a stray include - never
  copy that code into it.
- Code from permissive projects keeps its notice and gets a row in the
  app's `THIRD_PARTY_NOTICES.md`; a compiled-in dependency also goes into
  `scripts/collect-licenses.sh`.
- `heimdall_v2/`, `gr-krakensdr_v2/`: GPL-3.0-or-later. `plugins/sdk/`,
  `win/`, root scripts, `docker/`, `windows/`, `pi-image/`, `scripts/`, `tests/`, `.githooks/`,
  `.github/`: MIT. `kraken_doa_v2/web_vendor/`: third-party files, each
  under its own licence (and everything bundled in them: rows + texts in
  `THIRD_PARTY_NOTICES.md`).
- Pull requests tick the contribution-terms sentence; it is identical in
  `.github/PULL_REQUEST_TEMPLATE.md`, `CONTRIBUTING.md` and
  `.github/workflows/contribution-terms.yml` (runs on
  `pull_request_target`: never check out or run PR code).

### Secrets and git
- `doa_settings.json`, `api_token`, `server.key`, `krakensdr-ca.key`,
  `secrets/` stay untracked. A clean filter (`scripts/git-secrets-clean`)
  blanks API keys and station coordinates in committed settings JSON;
  `.githooks/pre-push` blocks secrets, map provider keys, voice codecs and
  `*.exe` / `*.dll`.
- Voice codecs (ETSI TETRA, AMBE / mbelib, libfdk-aac) are never committed
  or packaged. Codec 2 (LGPL) is dlopened from the distro package.

### Testing
- `tests/run.py` (quick, ~2 min) after a change; `tests/run.py full` (every
  decoder signal, both apps end to end, the page) before a merge;
  `tests/run.py final`, last, also makes the Windows, macOS, Raspberry Pi and
  Arch builds on this PC (`tests/crossbuild/setup.sh` once). A fixed bug gets
  a check that failed before the fix. No suite covers real dongles.

### Testing run.sh
- A copy of run.sh still stops the live stack (tmux session `krakensdr`,
  stale-process sweep): give it its own `TMUX_SESSION` and stub out
  `stop_stale`. It also autobuilds with a page on 8070 / 8080:
  `NO_AUTOBUILD=1`, or `BUILD_PAGE_HTTP_PORT` / `_HTTPS_PORT`.

### Waiting for long runs
- Every wakeup re-sends the whole context, so wait in one foreground
  command capped near the Bash limit (600 s) that checks every few seconds
  and returns as soon as the run ends or its process dies:
  `timeout 590 bash -c "while kill -0 $PID 2>/dev/null && ! grep -qs '== done' $LOG; do sleep 5; done"`.
  Repeat it until the run is done. Never a bare `sleep N`, and no
  2-3 minute caps.

## Dependencies

- **librtlsdr**: the krakenrf fork, linked statically from
  `librtlsdr/build/src/librtlsdr.a`. heimdall needs 578b43d or later
  (`RTLSDR_FIX_MARK`); make fast-forwards an older clone softly
  (`scripts/librtlsdr-update.sh`); the Dockerfile pins `LIBRTLSDR_COMMIT`
  (move both together). Don't install `librtlsdr-dev` (a distro
  `librtlsdr0` shadowing a shared build loses the sample-clock servo and
  GPIO control); distro rtl-sdr packages may stay. Feature flags and
  history: `docs/dev/librtlsdr-fork.md`.
- **uWebSockets** pinned (`UWS_COMMIT` fe7da4cb; newer master fails to link).
- **FFT**: vendored pffft in both apps (plugins via
  `plugins/sdk/kraken_fft.hpp`); nothing in the suite links FFTW except
  gr-krakensdr_v2.
- **liquid-dsp**: v1.7.0 from source (`kraken_doa_v2/liquid.mk`, static,
  no FFTW / libfec).
- **libdatachannel** (WebRTC): v0.24.9 from source (`kraken_doa_v2/rtc.mk`, static).
- **System**: libusb-1.0, cmake, Eigen3, OpenSSL, Opus, zlib, SQLite,
  pkg-config, a C++20 compiler (`make deps` / install.sh).

## Platform notes

- **Windows** (`docs/dev/windows.md`): static exes from the same Makefiles
  under MSYS2 UCRT64 (`WIN_MARCH ?= -march=x86-64-v3`); exes link to `.tmp`
  and are moved into place; `krakensdr.exe` does run.sh's job; dongles need
  WinUSB (Zadig). USB control transfers are slow and serial, so heimdall
  tunes dongles one by one and coalesces 8092 retunes. The AI assistant gets
  no shell there.
- **macOS** (`docs/dev/macos.md`): same Makefiles (`MACOS`), Homebrew, Apple
  clang 14 compatible (no floating-point `std::from_chars`). Docker can't
  pass USB through; CMakeLists.txt and the boot service aren't ported.

## Maintaining this file

Keep it under ~20k characters. Add a rule here only if most sessions need
it; details, measurements and history go in the component `CLAUDE.md`
files or `docs/dev/`. Same for `heimdall_v2/CLAUDE.md` and
`kraken_doa_v2/CLAUDE.md`: rules there, a feature's design and test
history in that folder's `docs/dev/`.
