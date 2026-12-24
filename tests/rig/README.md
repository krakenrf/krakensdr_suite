# The fake-dongle rig

The real heimdall without a KrakenSDR: `fakertl.cpp` takes librtlsdr's place
and streams a scene of signals from simulated dongles in real time; `rig.py`
builds, starts and reads it; `receiver.py` puts a real kraken_doa behind it.
Linux only. Used by `tests/suites/heimdall-rig`, `heimdall-modes`, `doa` and
`page`; the start of `rig.py` and `receiver.py` shows a test of your own.

- `rig.build(out)` links the checkout's own objects (compiled first when they
  are old) to the fake and writes `<out>/rig/kt_heimdall`. No libusb in it.
  The fake compiles against `librtlsdr/include/rtl-sdr.h` of the checkout, so
  the fork's header is not copied here.
- heimdall's ports are constants; the fake takes over `bind()` and moves them
  to the ones in `FAKE_PORTS` (`8070=36000,...`). Any other port is refused:
  the executable can't touch the live ones.

## What the fake dongles do

Sample streams at 2.4 MS/s with a common time base; retunes, gain changes and
packet delivery that take time; the noise source on a GPIO pin; a phase per
dongle that changes with frequency and gain, a lag per dongle that the
sample-clock register really moves, both also on the signals; dongles that
lose packets, stall, or refuse a retune.

Not modelled: the tuner's filter shape (only a flat band edge), IQ imbalance,
DC offset, images, clipping behaviour beyond the 8-bit limit, clock drift,
USB errors other than the ones below, the tuner AGC, the Wideband board, the
KerberosSDR's switches. A pass here says nothing about signal quality on
real hardware.

## The scene

`Heimdall(scene=...)`, `h.scene(...)` while it runs:

```json
{"noise_dbfs": -45, "signals": [
  {"type": "cw", "hz": 446.05e6, "dbfs": -26, "phase_deg": [0, 31, -80, 12, 55]},
  {"type": "fm", "hz": 446.1e6, "dbfs": -30, "dev_hz": 2500, "tone_hz": 1000},
  {"type": "band", "hz": 446.3e6, "dbfs": -26, "bw_hz": 25000}]}
```

Absolute frequencies; levels at the highest gain; `band` is noise of that
width (steps of 25 kHz); `phase_deg` is what each antenna sees of it, the
direction (`tests/suites/doa/run.py` computes it for a UCA and a ULA).
`rig.EVERYWHERE` is a signal every tuner hears at every frequency.

## The knobs

While it runs: `h.ctl(phase_deg=[...])` adds a phase per dongle,
`h.ctl(stall=[2])` stops dongle 2's packets, `h.once(2, lose=1)`,
`h.once(2, fail_tunes=1)`, `h.once(2, fail_gains=1)` hit the next ones.
`h.gpio()` lists every GPIO write.

At the start, `Heimdall(..., lag='0,3.4,-2', devices=3)`, or `FAKE_...` in the
environment:

| Knob | Default | |
|---|---|---|
| `DEVICES`, `SERIALS`, `TUNER` | 5, `1000,1001,...`, `R820T` | what is attached |
| `LAG`, `LAG_SIGN` | 0, 1 | samples each dongle lags; which way the clock register moves it |
| `PHASE_SPREAD` | 1 | 0 = every dongle's phase is the same |
| `NS_GPIO` | 0 | the noise source's pin (1 on dongle 0 = `--ext_noise`) |
| `NS_DBFS`, `NS_GAIN_DB` | -15, 0 | its level, and a list of offsets per dongle |
| `NOISE_DBFS`, `ADC_DBFS` | the scene's (-38), -60 | receiver noise, converter noise |
| `HALF_BAND_HZ` | 1200000 | signals farther from the tuner's centre are gone |
| `TUNE_MS`, `FAST_TUNE_MS`, `FINISH_MS`, `FINISH_RC` | 3, the same, 0.3, 0 | retune times; what the fast retune's end returns |
| `GARBAGE_MS`, `GARBAGE_DBFS` | 0, -6 | a burst after every retune |
| `GAIN_MS`, `GAIN_FAST_MS` | 1, 0.3 | gain changes |
| `LATENCY_US`, `JITTER_US` | 1000, 0 | USB delivery |
| `LOSE_DEV`, `LOSE_EVERY` | -1, 0 | one packet in so many never comes |
| `CORR_LOG` | | a file for every sample-clock write |
| `SEED` | 1 | |
