# Manual calibration mode

Added 2026-12-17 (job 9b1c532d). Code: `src/dsp/manual_calibration.{hpp,cpp}`,
the gates in `compensation.cpp` / `correlation.cpp`, the commands in
`tcp_control_server.cpp` and `web_server.cpp`, the page's Mode selector and
Manual calibration block in `index.html`.

## What it is

A setting of coherent mode, `calibration_mode` = `auto` (the default) or
`manual`, saved in `heimdall_settings.conf`. It is not an operating mode:
wideband scan / independent / sweep work as before, and the setting applies
whenever heimdall is in coherent mode.

In manual mode heimdall never calibrates on its own. It starts
uncalibrated - identity compensation, the lag servo idle, the noise source
off - and the user drives each part:

| Part | 8092 | 8070 (text frame) | Page |
|---|---|---|---|
| The mode | `{"command":"set_calibration_mode","mode":"auto"\|"manual"}` | `CAL_MODE:auto\|manual` | Calibration Settings: Mode |
| Noise source | `{"command":"set_noise_source","enable":true\|false}` | `BIAS_TEE_ENABLE` / `_DISABLE` | Noise source switch |
| Sample sync (lag servo until CONVERGED) | `{"command":"calibration_step","step":"lag"}` | `CAL_STEP:lag` | Sync Samples |
| Phase calibration (phasor + per-bin EQ, applied) | `{"command":"calibration_step","step":"phase"}` | `CAL_STEP:phase` | Calibrate Phase |
| Both, from scratch | `{"command":"calibration_step","step":"full"}` (also `reset_lag_compensation`) | `CAL_STEP:full` (also `FORCE_RECAL`) | Full Calibration |
| Apply the last measurement (no measuring) | `{"command":"apply_calibration"}` | - | - (control port only, see below) |
| Clear it: the raw stream | `{"command":"clear_calibration"}` | `CAL_CLEAR` | Clear |
| Check Calibration (measure, report only) | `{"command":"check_calibration"}` | `CHECK_CAL` | Check Calibration |
| The FFT graphs | - | `FFT_ENABLE` / `FFT_DISABLE` | FFT graphs switch |

Every command answers at once: 8092 `{"status":"success","message":...,
"calibration_mode":...}` or `{"status":"error","message":<the reason>}`; the
8070 sender gets `CAL_REPLY:{"ok":bool,"message":...}` and every page a
fresh STATE. A step's progress and outcome are in the status (below).

Apply the last measurement has no page button or 8070 command (removed
2026-12-17, Carl: it looked useless). After Calibrate Phase the measurement
is already applied, so the button only undid a Clear, and Calibrate Phase
does that in a few seconds with a fresh measurement. `apply_calibration`
stays on 8092 for scripted with / without comparisons (instant, no noise
source in between).

The new 8092 names were checked against the substring matching (commands
match by substring, in dispatch order): none contains, or is contained in,
another command's name. They sit just before `check_calibration`.

## The state

`manual_calibration_state()` (status `calibration_state` and
`manual_calibration.state`): `calibrating` while a step (or plain
`--kerberos`'s recalibration) runs; else `calibrated` / `stale` when the
phase machine is CONVERGED (stale = `manual_cal_stale`); else
`uncalibrated`. `manual_cal_stale` is the old `kerberos_cal_stale` (one flag
for both manual workflows).

What each event does in manual mode (decided here; plain `--kerberos`
behaves as before):

| Event | Manual mode |
|---|---|
| Start-up | `manual_enter_uncalibrated("startup", park)`: noise off, FFT off, lag + phase machines reset, identity. `init_rtlsdr_device` / `open_active_devices` don't switch the noise source on (`manual_cal_only()`). |
| Retune / gain / mixer side / ring (`begin_retune_cooldown`, `handle_settings_change`), a scanner hop | The applied compensation stays, marked STALE (0x200); the saved measurement is marked stale. No cooldown, no recalibration. |
| Per-bin EQ switched on / off | `handle_settings_change` -> STALE (off drops the taps at once; the phasor belongs to the equalized stream). The next phase step measures with the new setting. |
| Coherence loss (watchdog) | `recover_coherence` -> `manual_enter_uncalibrated` (no park): the flush re-pairs the streams, the machines are reset, identity; the event is counted and reported (`manual_calibration.event`); a running step fails with the reason. The user's noise source and FFT graphs stay. Outside coherent mode the normal flush-only path runs. |
| Element-count change | `manual_enter_uncalibrated(.., park)`: uncalibrated, noise and FFT off (the reopen leaves the hardware's noise off). Apply refuses a measurement made with another channel count. |
| Leaving coherent mode and coming back | The KerberosSDR rules of `return_to_coherent_locked`: a calibration that was CONVERGED on the way out is restored (with its EQ when the tuners are back where it was measured), STALE when the tuners moved or the EQ changed; otherwise uncalibrated. After a sweep whose lags may have moved a line says so (run the full step). |
| Periodic check | Never runs. |
| Check Calibration | Allowed in every state with no step running: measures what is applied (8 snapshots, noise source + FFT engaged and restored) and reports; never recalibrates, never counts a recalibration. While it runs the steps, the noise switch and Apply / Clear are refused. |
| FORCE_RECAL (web), `reset_lag_compensation` (8092) | The full step (the watchdog maps a latched `force_recalibration` to it too). |
| auto -> manual | A settled calibration (CONVERGED, no recovery) is kept and becomes the measurement Apply restores. Anything in flight (start-up, retune recal, recovery) is stopped: noise off, FFT off, unconverged lag channels parked, identity. A pending `force_recalibration` / `scanner_cal_deferred` is dropped. |
| manual -> auto | A running step is cancelled; `force_recalibration` starts the normal automatic calibration (coherent mode; otherwise the return to coherent mode recalibrates). |
| A discrete scan starts | A running step is cancelled (supervisor). Nothing is deferred. |

Hardware variants: plain `--kerberos` reports `calibration_mode` manual,
`set_calibration_mode manual` is a no-op success, `auto` is refused with the
reason (no noise-source switch; `--kerberos_sw`); the steps, the noise
switch and Apply / Clear are refused there (its workflow stays the KerberosSDR
one: Full Recalibration with the antennas disconnected). `--kerberos_sw`,
`--wideband` and `--ext_noise` allow manual mode (the noise source is
switched through `set_bias_tee_all_devices()`, which handles every
variant). Generic RTL-SDRs refuse every command with the
`GENERIC_NO_CALIBRATION_REPLY` wording.

## The steps

Started synchronously by the command (under `manual_mutex`), supervised by
`manual_cal_tick()` on the coherence watchdog's 100 ms tick.

- Preconditions (else refused with the reason): manual mode (not plain
  `--kerberos`, not generic), coherent mode, no element-count change, no
  discrete scan, no step running, no Check Calibration running or
  requested, no recovery. The phase step also needs every lag CONVERGED
  ("run the lag step first").
- Start: what the user had (noise source, FFT flags) is noted; the noise
  source on if off; FFT on; the tight L2-raw cap (`L2_RAW_CAL_MAX`).
  - lag: `reset_lag_compensation_all_channels()` (registers 0, MEASURING,
    L1 + L2 flushed). A phase correction applied now stays applied, marked
    STALE (it was measured at the old lags), so does the saved measurement.
  - phase: `reset_phase_state_locked(MEASURING_INITIAL_PHASE)` (identity,
    EQ dropped) + an L2 flush.
  - full: lag reset + `reset_phase_state_locked(WAITING_FOR_LAG_COMPLETION)`
    - the automatic start-up sequence, without `recovery_in_progress`.
- Done: lag when every active lag is CONVERGED; phase / full when the phase
  machine reaches CONVERGED with every lag CONVERGED (the measurement is
  snapshotted then: phasor per channel + the EQ taps). `complete_phase_
  calibration_locked()` leaves the noise source and the FFT to the step
  (`manual_step_owns_phase()`).
- Failed: a channel's `lag_no_peak` (lag stage), a lag out of tolerance
  during the phase step (`check_lag_during_phase_recal` posts the reason
  instead of handing the channel back to the servo; no peak at all is
  still a coherence loss), the timeout.
- Cancelled: the mode set to auto, coherent mode left, a discrete scan.
- End (any result): the step is cleared first (the gates close); failed /
  cancelled: unconverged lag channels parked (register 0, MEASURING), a
  phase measurement in flight dropped (identity; Apply restores the last
  measurement); the noise source switched OFF if it was off before (never
  switched on here); the FFT flags restored; the L2-raw cap back to
  `L2_RAW_MAX`; the result recorded (`manual_calibration.last`).

Timeouts (`manual_calibration.cpp`): lag 90 s (the servo locks in ~5-25 s on
hardware; the no-peak detector reports after `LAG_NO_PEAK_WARN_S` = 60 s of
servoing), phase 60 s (seconds normally; its per-bin window gives up after
15 s), full 150 s (both; the watchdog's recovery cap is 120 s).

## The gates (what keeps the machines idle outside a step)

The automatic calibration idles its machines by turning the FFT off; manual
mode must let the user look at the correlation (noise source + FFT on)
without anything advancing or latching:

- `manual_lag_acquisition_allowed()`: the lag servo acquires only in a lag /
  full step. `process_channel_lag_compensation` parks a non-CONVERGED
  channel otherwise (as with the noise source off: a SERVOING channel's
  register is zeroed). A CONVERGED channel keeps its lock; its drift
  warning is silent in manual mode with the noise source off (the readings
  are of the antennas then).
- `manual_phase_start_allowed()`: WAITING_FOR_LAG_COMPLETION moves on to the
  phase measurement only in a phase / full step.
- `correlation.cpp`: in manual mode with no step running the eigen phases
  are computed in every state (the graphs and `channel_measured`), also in
  CONVERGED without `user_override`; during a step exactly what the
  automatic calibration computes.
- `recovery_settings_changed()` also restarts a manual phase / full step's
  phase stage on a settings change.

Invariants (tested, see Tests): I1 outside a step no sample-clock register
is written and the phase machine does not move, also with the noise source
and FFT on; I2 after any step end every register is 0 (converged channels
froze at 0, the others are parked); I3 the noise source after a step is what
it was before; I4 the state is consistent (a step -> calibrating; phase 4 ->
calibrated / stale as the flag says; else uncalibrated); I5 a step ends
within its timeout + one tick.

## Locks

`manual_mutex` (file-local) serialises the manual state. Order: (settings_mutex
->) manual_mutex -> phase `state_mutex` -> fft `control_mutex` ->
`device_io_mutex`. `set_operating_mode` / the element-count change hold
settings_mutex and call `manual_enter_uncalibrated` - so the manual code
never takes settings_mutex (`settings::save()` uses its own
`g_settings_mutex`). The gates and the hooks called under `state_mutex`
(`manual_step_owns_phase`, `manual_cal_note_settings_changed`,
`manual_cal_post_failure`) read / write atomics only. Check Calibration
takes a token under `manual_mutex` (`manual_cal_try_begin_check`) so a step
and a check never overlap; `cal_check_running` is set before the request
flag is cleared.

## Status (8092 status and the web STATE)

Always: `calibration_mode` ("manual" for plain `--kerberos` too),
`noise_source`, `phase_state` (the 8091 low byte), `manual_calibration`:

```json
{"steps_available": true,            // the steps exist here (manual mode, not plain --kerberos)
 "state": "uncalibrated|calibrating|calibrated|stale",
 "stages": {"lag": true, "phase": false, "eq": false},   // applied now
 "stale": false,
 "step": "none|lag|phase|full", "stage": "|lag|phase|per_bin|verify", "step_s": 0.0,
 "last": {"step": "lag", "result": "none|done|failed|cancelled", "message": "...", "s_ago": 12.3},
 "measurement": {"available": true, "stale": false, "eq": true,
                 "channels": [{"amp_db": 0.0, "phase_deg": 0.0}, ...]},   // the phasor Apply restores
 "event": {"what": "coherence lost - ...", "count": 1, "s_ago": 40.2}}
```

and per channel `channel_lag` (live lag in samples vs the reference; null
with the FFT graphs off), `channel_lag_state` ("ref" / "measuring" /
"servoing" / "converged") and `channel_measured` (the live measured
`{amp_db, phase_deg}` vs the reference, null unless the set's phases are a
measurement). The applied phasor is `channel_comp` (as before).
`calibration_state` is present whenever calibration is manual (plain
`--kerberos` or manual mode).

8091 header: `0x4000` = manual calibration mode, never together with
`0x100` (plain `--kerberos` keeps its own bit); `0x200` STALE in both
manual workflows. An unreleased trial once used `0x4000` for Auto gain
(round 10); it never shipped.

## Lag clear: not implemented

"Clear" removes the phase correction and the EQ but keeps the sample sync.
A lag clear would have to put back the inter-channel skew the servo
removed. The servo does not hold that as an offset: it drives the
sample-clock register to move a channel's stream until the lag reads 0 and
then writes the register back to 0 - the correction is integrated into the
stream position and leaves no state to undo (only the sub-sample
`frac_delay` trim is held). Restoring the raw lag would need a servo target
offset (lag servoed to a stored non-zero value), a new mode of the servo
that the calibration decisions (calibration.md) don't cover. Not clean, so
not done; a lag step (or a restart) re-measures.

The way back to raw lags is a restart (2026-12-17, Carl: "a restart button
that will restart heimdall and reset the sample lags"): the Calibration
card's **Restart heimdall** (`RESTART`, `core/restart.hpp`, the same path
as the control port's `restart`) exits with `KRAKEN_RESTART_EXIT` and the
supervisor starts heimdall again. The dongles reopen with new USB start
offsets (new integer lags), every sample-clock register at the device's
default (0) and no `frac_delay`; nothing of the servo is saved in
`heimdall_settings.conf`. `calibration_mode` is saved, so manual mode comes
back uncalibrated - the raw stream again. Without a supervisor the button
is disabled (`restart_available` false in STATE).

## Clients

- kraken_doa: `server_manual_cal` from 0x4000; `server_manual_calibration()`
  (KerberosSDR or manual mode) replaces the KerberosSDR test where a scanner
  waits for a calibration (`sf_scanner`, `continuous_scanner`,
  `trunk_follow`); the status JSON has `manual_cal` and `cal_state`; the
  page's calibration banner says "Manual calibration" with the state. DoA
  keeps running (it is gated on the noise source only).
- gr-krakensdr_v2: masks the low byte; `coherent_only` gates on the noise
  source and retuning, which is right for manual mode too.

## Tests (2026-12-17, the fake rig and the real KrakenSDR)

Scratch: `/home/carl/.claude/jobs/9b1c532d/tmp/wa/` (scripts/, results/).
The fake rig (memory: heimdall fake-rtlsdr rig) in a scratch copy with two
knobs added for these tests: `FAKE_LAG="l0,l1,.."` (per-device stream lag
against the noise source; the sample-clock register moves it by `corr * P`
per packet, so the servo really converges it) and `FAKE_CORR_LOG=<file>`
(every register write). Suites: `t_manual.py` (every transition, the
inter-channel phase and lag checked on the 8091 samples), `t_invariants.py`
(idle / no-peak / randomized: I1-I5), `t_auto.py` (auto regression),
`t_page.py` (the 8070 page in headless Chromium), `t_kd.py` (kraken_doa's
banner), `t_hw.py` (the real KrakenSDR).

| Suite | Result |
|---|---|
| t_manual (fake rig, lags 0,3,-2,5,1) | 84/84: lag step 2.4-3 s, full 3-15 s; 8091 phase < 2 deg applied, raw after Clear, < 2 deg re-applied; retune / gain -> STALE, nothing recalibrates; Check report-only; refusals during a step; coherence loss and element change -> uncalibrated; manual -> auto CONVERGED 3.5 s, auto -> manual keeps it |
| t_invariants idle | 8/8 (I1 before and after a Sync Samples: 0 register writes, phase machine in 0 for 12 s with the noise source + FFT on) |
| t_invariants no-peak (CH1 2,000,000 samples off) | 9/9: the lag step fails at 60.6 s with the no-peak reason; every register 0; noise back off |
| t_invariants random (seed 7, 40 actions) | 93/93 (I4 after every action, I5 for every step) |
| t_auto | 17/17 (CONVERGED, retune / gain recalibrate by themselves, no 0x4000) |
| t_page (8070, desktop + 390 px phone) | 29/29 |
| real KrakenSDR, manual | 19/19: start lags -126 / -85 / -84 / +157 samples, nothing moved for 8 s with noise + FFT on; Sync Samples 21 s; phase step 1.1 s; 8091 phase < 0.7 deg; Clear restores the raw phase within 0.1 deg; full step 3.9 s; Check: lag 0.004, phase 0.13 deg; retune -> STALE, 0x4204 |
| real KrakenSDR, auto | 6/6: CONVERGED 22 s after start; Check 0.005 / 0.2 deg; retune / gain change recalibrate in 4.3 s; coherence_events 0 |
| kraken_doa banner (rig, headless Chromium) | 9/9: "Manual calibration · UNCALIBRATED / calibrating / calibrated / STALE", palette tokens, hidden in auto mode |

Mutants (each built into a rig copy; each must fail a suite): M1
`manual_lag_acquisition_allowed()` always true -> idle 2 failed (42
register writes, lags converged by themselves); M3
`manual_phase_start_allowed()` always true -> idle 2 failed (the phase
machine ran 1 -> 6 -> 4 after the sync); M4 no park at all (the step-end
`park_unconverged_lag()` and the per-tick gate's register zeroing) -> no-peak
I2 failed (CH1 register left at -5.9e-5). M2 (only the step-end park removed)
survives on purpose: the gate in `process_channel_lag_compensation` parks
the channel on the next correlation tick, so the two are belt and braces
(the step-end park makes it immediate). M3 survived the first idle scene (lags measuring: the lag
gate alone holds the phase machine there); the scene after a Sync Samples
was added for it. The first no-peak scene (20,000 samples) let the servo walk
the lag into the window in ~84 s at high load and so was timing-dependent;
2,000,000 samples cannot be reached in 90 s.
