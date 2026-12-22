# Manual calibration mode

Added 2026-12-17 (job 9b1c532d). Code: `src/dsp/manual_calibration.{hpp,cpp}`,
the gates in `compensation.cpp` / `correlation.cpp`, the commands in
`tcp_control_server.cpp` (and the manual-mode handling of the 8070 noise
switch / Full Recalibration / Check Calibration in `web_server.cpp`), the
banner in `index.html`.

**2026-12-22: manual mode is kraken_doa's Educational mode's.** The
8070 page lost its Mode selector and Manual calibration block (and the
`CAL_MODE:` / `CAL_STEP:` / `CAL_CLEAR` / `CAL_SCRAMBLE` frames); the mode
and every step are set over 8092, by kraken_doa's Calibration lab
(`kraken_doa_v2/docs/dev/educational-doa.md` part B) or a script.
`calibration_mode` is no longer saved: heimdall always starts automatic (a
`calibration_mode=manual` line in an older settings file is logged and
ignored), and kraken_doa sends `set_calibration_mode auto` when Educational
mode is switched off. The 8070 page still shows the state in its banner
("Manual calibration (Educational mode) · ...") and keeps manual mode's
locks (no periodic check; Full Recalibration hidden).

## What it is

A setting of coherent mode, `calibration_mode` = `auto` (the default) or
`manual`, not saved (heimdall starts `auto`). It is not an operating mode:
wideband scan / independent / sweep work as before, and the setting applies
whenever heimdall is in coherent mode.

In manual mode heimdall never calibrates on its own. It starts
uncalibrated - identity compensation, the lag servo idle, the noise source
off - and the user drives each part:

| Part | 8092 | 8070 (text frame) | Page |
|---|---|---|---|
| The mode | `{"command":"set_calibration_mode","mode":"auto"\|"manual"}` | - | (kraken_doa's Calibration lab: Manual) |
| Noise source | `{"command":"set_noise_source","enable":true\|false}` | `BIAS_TEE_ENABLE` / `_DISABLE` | Noise source switch |
| Sample sync (lag servo until CONVERGED) | `{"command":"calibration_step","step":"lag"}` | - | (lab: Sync samples) |
| Phase calibration (phasor + per-bin EQ, applied) | `{"command":"calibration_step","step":"phase"}` | - | (lab: Measure + Apply Phase Corrections) |
| Phase measurement only: kept for Apply, what was applied before comes back | `{"command":"calibration_step","step":"measure"}` | - | (lab: Measure Phase) |
| Both, from scratch | `{"command":"calibration_step","step":"full"}` (also `reset_lag_compensation`) | `FORCE_RECAL` | (hidden in manual mode) Full Calibration |
| Apply the last measurement (no measuring) | `{"command":"apply_calibration"}` | - | (lab: Apply Phase Corrections) |
| Clear it: the raw stream | `{"command":"clear_calibration"}` | - | (lab: Clear) |
| Check Calibration (measure, report only) | `{"command":"check_calibration"}` | `CHECK_CAL` | Check Calibration |
| The FFT graphs | - | `FFT_ENABLE` / `FFT_DISABLE` | FFT graphs switch |

Every command answers at once: 8092 `{"status":"success","message":...,
"calibration_mode":...}` or `{"status":"error","message":<the reason>}`; the
8070 sender gets `CAL_REPLY:{"ok":bool,"message":...}` and every page a
fresh STATE. A step's progress and outcome are in the status (below).

Apply the last measurement has no 8070 button or command (removed
2026-12-17: it looked useless; since 2026-12-22 the 8070 page has no
manual controls at all). kraken_doa's lab offers it as **Apply Phase
Corrections**, enabled when the measurement isn't the one applied. After Calibrate Phase the measurement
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
  - measure (2026-12-22): as phase, after noting what is applied now
    (phasor, EQ taps, stale; or nothing). Done, failed or cancelled, that is
    put back (`put_on_locked`; STALE if a setting changed meanwhile), and
    the result is the measurement Apply uses. `measurement.applied` in the
    status: the correction on the stream is the last measurement.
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

and per channel `channel_lag` (live lag in samples vs the reference: from
the FFT graphs' correlation when they are on; with them off, in coherent
mode with calibration manual and the noise source on, from the lag monitor
below; else null - with the noise source off there is no common signal to
read), `channel_lag_state` ("ref" / "measuring" /
"servoing" / "converged") and `channel_measured` (the live measured
`{amp_db, phase_deg}` vs the reference, null unless the set's phases are a
measurement). The applied phasor is `channel_comp` (as before).
`calibration_state` is present whenever calibration is manual (plain
`--kerberos` or manual mode).

8091 header: `0x4000` = manual calibration mode, never together with
`0x100` (plain `--kerberos` keeps its own bit); `0x200` STALE in both
manual workflows. An unreleased trial once used `0x4000` for Auto gain
(round 10); it never shipped.

## Lag shift and scramble (added 2026-12-21, job 9b1c532d)

A lab teaching synchronisation wants to see the raw inter-channel lags,
remove them (Sync Samples), then put lags back and repeat without a
restart. A "lag clear" cannot restore the old lags: the servo moves each
stream by driving its sample-clock register until the lag reads 0 and then
writes the register back to 0, so the correction lives in the stream
position and leaves no state to undo (only the sub-sample `frac_delay`
trim is held). What exists instead: a **lag shift** moves the streams by
known amounts with the same register, open loop - channel i runs its sample
clock at -sign(s_i) x ppm for |s_i| / (ppm x 1e-6 x 2.4e6) s, then its
register goes back to exactly 0 (50 ppm for 1 s = 120.02 samples). A
**scramble** is a shift by random amounts. The calibration decisions
(calibration.md) are untouched: the servo, its actuator and the lag machines
work as before; a shift only writes the register while nothing else may.

Code: `src/dsp/lag_shift.{hpp,cpp}` (the timer and its state),
`manual_cal_shift_lags` / `_scramble_lags` / `_cancel_lag_shift` in
`manual_calibration.cpp` (preconditions under `manual_mutex`), the 8092
commands in `tcp_control_server.cpp`, `CAL_SCRAMBLE` in `web_server.cpp`,
the **Scramble lags** button in `index.html`. Every register write now goes
through `write_sample_clock_corr()` (`sdr_device.hpp`), which keeps what the
register holds (`SDRDevice::sample_corr`) for the status.

| 8092 | 8070 | What |
|---|---|---|
| `{"command":"shift_lags","samples":[0,s1,..],"ppm":50}` | - | channel i's lag moves by s_i (the sign `channel_lag` reports: it then reads old + s_i) |
| `{"command":"scramble_lags","max_samples":100,"ppm":50}` | - (`CAL_SCRAMBLE` until 2026-12-22) | a random s_i per non-reference channel, then as shift_lags |
| `{"command":"cancel_lag_shift"}` | - | every register back to 0 now; the part moved so far stays |

- `samples`: one value per channel, fractional allowed; `samples[0]` (the
  reference) must be 0; shorter than the channel count = the rest 0; more
  values than channels, a non-number or |s_i| > 10000 is refused.
- `ppm`: optional, default 50, > 0; rounded to whole register counts
  (2^-24 = 0.0596 ppm each; 50 -> 839 counts = 50.0083 ppm) and clamped to
  1 .. 0x1FFF counts (0.0596 .. 488.22 ppm, the fork's own clamp; clamped
  as a double, so a huge ppm can't wrap to the slowest rate).
- Bounds (review, 2026-12-21): a shift that would take more than
  `LAG_SHIFT_MAX_SECONDS` (120 s; a tiny ppm) is refused, and so is one that
  would put a channel more than 10000 samples from its last sync (what the
  shifts moved since a lag / full step finished, automatic mode came back
  or the channels were reopened: `lag_shift_note_synced()`): repeated
  shifts no longer walk the streams out of the correlation's reach.
- scramble (since 2026-12-22): each channel goes TO a lag uniform in
  [max/4, max], random sign, 0.1 samples, counted from its last sync - what
  earlier shifts moved is taken off, so repeats never pile up; `samples` is
  the move, `lags` in the reply where it ends. `max_samples` in (0, 10000],
  default 100. Without `ppm` the rate follows the distance: 50 ppm, faster
  to be done in ~8 s, at most 6000 counts (357.6 ppm, the lag servo's own
  ceiling, 858 samples/s): 100 samples 0.8 s, 10000 11.7 s, from -10000 to
  +10000 23 s.
- Why 10000 (it was 2000): the lag correlation reaches +-16384 samples and
  its peak shrinks with the overlap (at 10000: 6384 samples, peak / mean
  ~70 on the rig; the servo's no-peak limit is 8).
- **Pairing while scrambled far** (`l1_keep_pairing`, set while the streams
  are more than a quarter packet apart): packet rounds then overlap in
  time, so the arrival-based L1 flush may find no quiet point, and a flush
  served in the middle of a set dropped the channels already collected - a
  channel slipped by a packet, out of reach (seen on the rig: the sync's
  own flush, no peak, 90 s timeout). While set, the drain completes the set
  before it serves a flush and the flush drops the same number of packets
  from every device. Cleared by a sync, automatic mode, leaving coherent
  mode, an uncalibrated re-pair and a sync that found no peak.
- Reply (success): `{"status":"success","message":"lag shift started" |
  "lags scrambled","calibration_mode":"manual","samples":[...],"seconds":x,
  "ppm":x}` - `samples` as applied (the span is timed to the nanosecond, so
  equal to the request), `seconds` the longest span, `ppm` the quantised
  rate. cancel: `"lag shift cancelled (the part moved so far stays)"` or
  `"no lag shift running"` (success either way). Errors: the usual
  `{"status":"error","message":<reason>}`.

Timing: all registers are written back to back, the longest span first
(the timer can end a span only after the last write, so a short span goes
last and isn't stretched by the others' writes), each span timed from its
own write: the middle of that write call, a USB control transfer of ~1-2 ms
on hardware), then a timer thread (`lag-shift`, realtime priority
`RT_PRIO_LAG_SHIFT` best-effort) sleeps to each channel's end - a condition
variable to 2 ms before it, a plain sleep for the rest - and writes 0. A
cancel (or an event below) writes 0 to every channel at once. The shift
counts as running from before the first write: a cancel arriving during the
writes waits for them and then stops every channel (the first build missed
such a cancel - a recovery could then start the servo on a shifting
register). The status's
`achieved` is the move computed from the actual write times, so it is right
even when a span ended late.

Refused (error, nothing changes) unless calibration is manual
(`manual_cal_only()`: manual mode or plain `--kerberos` - the KerberosSDR
has the same register); outside coherent mode (independent, sweep, wideband
scan); with generic RTL-SDRs (also cancel); during an element-count change,
a discrete scan, a calibration step, a Check Calibration, a recalibration
(plain `--kerberos`'s, or a pending `force_recalibration`); while a shift
runs. During a shift the steps (and `reset_lag_compensation`, FORCE_RECAL),
Check Calibration (8092 and 8070) and a second shift are refused with "a
lag shift is running ...". The noise source switch, Apply and Clear stay
allowed (they don't touch the register).

What cancels a running shift (registers to 0, `state` cancelled, `message`
= the reason): a retune, gain, mixer-side or ring change
(`begin_retune_cooldown`), leaving coherent mode (`set_operating_mode`), an
element-count change (before the handles close), a coherence recovery
(`recover_coherence`, `manual_enter_uncalibrated`), the calibration mode set
to auto, a discrete scan (the watchdog tick), shutdown / restart (before the
dongles are released).

What a shift does to the state: a shifted channel is no longer
sample-synchronised - its lag machine goes back to MEASURING (lock and
`initial_calibration_complete` cleared, `frac_delay` kept: the shift adds to
the stream), so `channel_lag_state` reads `measuring`, `stages.lag` false and
Calibrate Phase asks for Sync Samples first. A phase correction applied now
stays applied, marked STALE (so is the saved measurement), as a sync step
does. Nothing flushes, recalibrates, servos or counts a coherence event:
outside a step manual mode's gates keep the lag servo idle in MEASURING (it
writes the register only from SERVOING), the phase machine waits, the
periodic check does not run, the watchdog's triggers are buffer overflows /
stalls (a 2000-sample shift is an eighth of a packet, nothing overflows) and
the phase recalibration's lag check (only in a phase step). Plain
`--kerberos` idles its machines with the FFT off and no noise source; a
MEASURING channel there never engages the servo either.

Status (8092 `get_status` and the 2 Hz broadcast, the web STATE):

```json
"lag_shift": {"active": false, "state": "idle|running|done|cancelled", "s_left": 0.0,
              "ppm": 50.0083, "seconds": 0.7615,
              "samples": [0, 54.3, 91.4, -42.7, -82.3],     // as asked (the last / current shift)
              "achieved": [0, 54.312, 91.412, -42.717, -82.311],   // moved (while running: so far)
              "message": "", "s_ago": 0.1},                // cancel reason; since start (running) / end
"channel_sample_corr_ppm": [0, 0, 0, 0, 0]                 // each register now, ppm (servo or shift; 0 idle)
```

**The lag monitor** (`correlation.cpp`): with calibration manual, coherent
mode, the noise source on and the FFT graphs off, the correlation thread
measures the lags alone every 180 ms (~5.5 a second) on the newest set -
the same lag code as the graphs (`measure_channel_lag`: correlation peak,
Gaussian interpolation, phase-ramp refinement) with two FFT plans, no
traces, phases or WebSocket data - into `correlation_result.monitor_lags`,
which nothing calibrates on. `channel_lag` takes it when the graphs are off
(readings older than 1 s, or the noise source off: null). With the graphs on
`channel_lag` is the graphs' reading, as before (every correlation pass,
also on antenna signals with the noise off). Auto mode is unchanged (null
with the graphs off). The 8070 page's table still shows lags only with the
graphs on (its binary feed).

`cal_check` (the last Check Calibration / periodic check: `{"result":
"none|ok|drifted|no_verdict","lag":x,"phase":x,"running":bool}`) is in the
8092 status too now, the same object as the web STATE's (kraken_doa's
Calibration lab waits for `running` false before offering its result).

The way back to raw lags without a scramble is still a restart: the
Calibration card's **Restart heimdall** (`RESTART`, `core/restart.hpp`, the
same path as the control port's `restart`) exits with `KRAKEN_RESTART_EXIT`
and the supervisor starts heimdall again with new USB start offsets (new
integer lags), every register at 0 and no `frac_delay`. Since 2026-12-22
heimdall comes back automatic (it calibrates at once), and the lab has no
Restart button: Scramble lags is the lab's way to raw lags. Without a supervisor the
button is disabled (`restart_available` false in STATE).

### Tests (2026-12-22, 10000 samples and the measure step; the fake rig, no hardware)

`em/t_sync.py`: scramble 10000 -> sync four times: every channel back to
within 0.02 samples in 29 - 33 s, no coherence loss. `em/t_scr.py` (the
lab's buttons in headless Chromium): Measure leaves the identity / the
applied correction as it was, Apply puts on exactly the measured phases, a
scramble at the slider's end 2500 - 10000 samples per channel in ~11 s, a
second one still within +-10000. The fake receiver does not model packet
arrival times shifting with the lag: the pairing above is proven for the
mid-set flush only, not on dongles.

### Tests (2026-12-21, the fake rig; no hardware)

Scratch: `/home/carl/.claude/jobs/9b1c532d/tmp/w_lag/` (`t_lag.py`,
`t_lag_page.py`, `results/`). The rig copy there (`rig/README.txt`) models
the register as the hardware does: each write timestamped and integrated
over every packet's sample times (the lead's copy moved a whole packet's
lag by the value read at its generation, i.e. in 6.8 ms steps), quantised
as the fork (trunc, +-0x1FFF), and a fractional stream lag delays the noise
source by a 32-tap windowed sinc (before: rounded to whole samples).
Machine load 38-48 (other jobs) during the runs.

- `t_lag.py` (8092, 5 channels, FAKE_LAG 0/40/-25/90/10): **107/107** on
  this build (`results/t_lag_new3.txt`); on the base b2ca288c **23/90**
  (`results/t_lag_base_final_b2ca288c.txt`: every feature check fails -
  "Unknown command", no `lag_shift` / `channel_sample_corr_ppm` /
  `cal_check`, `channel_lag` null with the graphs off; the passes are
  preconditions).
  - scramble (defaults): samples -93.4 / -69.8 / 93.2 / 66.4, 0.7782 s at
    50.0083 ppm; the lags moved by the samples within 0.022; register spans
    0.7782 / 0.5816 / 0.7765 / 0.5532 s against 0.7782 / 0.5816 / 0.7766 /
    0.5533 planned; every register back to exactly 0, the reference never
    written; `achieved` within 0.007 of the samples.
  - fractional 12.25 / -7.5 / 30.75 / -3.3 at 20 ppm (20.0272 quantised):
    moved within 0.038. A shorter list moves only the channels given.
  - Refusals: s0 != 0, |s| > 2000 (both signs), 6 values for 5 channels, no
    / non-number samples, ppm <= 0, max_samples 0 / > 2000 - error and no
    register write. ppm 5000 -> 488.2216. During a shift: shift, scramble,
    the three steps, `reset_lag_compensation`, `check_calibration` refused;
    during a lag step: shift and scramble; auto mode, independent mode,
    generic RTL-SDRs (cancel too) refused.
  - cancel at ~half of a 1.67 s shift: every register 0 within 50 ms,
    nothing written after, lags moved 96.5 of 200 (`achieved` within 0.03
    of the measured move).
  - retune / gain change / leaving coherent mode during a shift: cancelled,
    registers 0 at once (not at the planned end).
  - a scramble of up to 400 samples at 100 ppm, then Sync Samples:
    converged in 20.8 s, lags within 0.015; Calibrate Phase then calibrated.
  - a scramble on a calibrated array: lag states measuring, the phase
    correction STALE; `coherence_events`, `raw_sets_dropped`, `recovering`
    unchanged, no step ran, no flush / recalibration / coherence line in the
    log, `lag_no_peak` empty.
  - `channel_lag` with the graphs off: null with the noise off, the raw
    lags (+-0.5) with it on, numbers (0 +- 0.01) after a converged step, 11
    distinct readings in 2 s during a shift; auto mode null as before.
  - `cal_check` in the 8092 status: `running` true right after
    `check_calibration`, then false with a result.
  - plain `--kerberos` (4 channels): shift accepted, three spans, all back
    to 0; `channel_lag` null (no noise source).
- `t_lag_page.py` (headless Chromium on the 8070 page): **16/16**
  (`results/t_lag_page_p1.txt`: the button after Clear, tooltip "Move each
  channel's samples by a random lag", the click sends CAL_SCRAMBLE, the step
  buttons disabled and the Step line "Scramble lags · 0.4 s left" while it
  runs, the lags moved by the reply's samples within 0.022, no dialog, no
  exception); on the base page the first check fails (no button,
  `results/t_lag_page_base_b2ca288c.txt`).
- The lead's restart suite (`t_rs.py`, the Restart button under a
  supervisor and without one) on this build: 36 / 36 and 9 / 9
  (`results/t_rs_{supervised,unsupervised}_new3.txt`), as on the base.
- An earlier run (normal-priority timer thread) had a span end 1.3 ms late
  (`achieved` 76.312 for 76.3): the timer thread is realtime now; `achieved`
  is right either way (it uses the write times).

Lag monitor cost (this PC, x86_64, load 35-48 from other jobs; a timing
patch in a scratch copy, `results/prof_*.txt`): per call 7.2-7.6 ms thread
CPU (5 channels: 5 forward FFTs 0.87 ms, the 4 lag measurements 6.1 ms of
which the phase-ramp refinement 4.5 ms), 10.2-10.8 ms wall; at 5.5 calls a
second about 4 % of a core - whole-process CPU 26.2-26.8 % with it against
23.1-23.2 % without (`LAGMON_OFF`). Pi 4 estimate from the one x86 / Pi 4
pair measured with the same build style (calibration.md, the per-bin EQ
design: 0.8-1.4 ms x86, 4.8-5.2 ms Pi 4, i.e. 4-6x): 30-45 ms a call,
16-25 % of one core while the monitor runs (manual calibration, noise
source on, FFT graphs off; nothing else then uses the correlation thread).
Not measured on a Pi. The phase-ramp refinement is most of it: without it a call
would take ~2.8 ms here (the peak interpolation alone; its accuracy not
measured).

The fake does not model the ~-0.05..-0.15-sample kick each register write
gives on real hardware (calibration.md); a shift writes each register twice,
so on hardware expect each channel's move to be off by about that much. Not
tested on hardware (the dev machine's KrakenSDR was in use).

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
