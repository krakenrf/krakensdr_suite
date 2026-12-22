# R820T IF VGA and 8-bit quantisation: the cause of the per-restart phase offset

*KrakenSDR / Array-2400 (`--wideband_2G4`) measurements, 2026-12-04 … 12-11. Raspberry Pi 5 running heimdall from this branch, krakenrf librtlsdr fork, dithering off; VSG60A as test source.*

## Summary

- With heimdall's fixed R820T IF VGA step 8 (16.3 dB) and an RF gain of 20 dB or less, the receiver noise in the 8-bit IQ stream is only **≈0.5 LSB rms** per rail (4–5 distinct codes). The stream is effectively undithered.
- In that regime a **weak narrowband signal** (CW at −45…−65 dBFS) acquires a phase error vs. CH1 of **10–25° that is re-randomised at every R820T tune / RTL re-init**. Strong or broadband signals, including the calibration noise, are not affected, so the noise calibration itself converges correctly.
- On the Array-2400 this appeared as a **15–28° per-restart offset** that survived every hardware change. **One setting fixes it:** IF VGA step 11 (+10.5 dB, ≈1.1 LSB noise) brings the restart-to-restart spread from 15–28° to **1.3–2.9°**, and step 13 to ≈0.1°.
- The stock KrakenSDR operating point (RF gain 49.6 dB) is only marginally affected (0.4–1.4°). The problem appears at the low RF gains a downconverter front end requires.

## 1. The symptom on the Array-2400

![Array-2400 restarts](img/7_array_vga_restarts.png)

18 full heimdall restarts with `--wideband_2G4`, RF gain 14.4 dB, alternating IF VGA 8 / 11 (13 twice). Per restart, 15 points over 2390–2510 MHz. Each point is a retune plus noise calibration, then a VSG CW at −30 dBm through 30 dB → 8-way splitter → array inputs, then the CW phase of CH2/3/4/0 vs CH1 read from heimdall's compensated stream (port 8091).

| Restart-to-restart std | CH2 | CH3 | CH4 | CH0 |
|---|---|---|---|---|
| IF VGA 8 (8 restarts) | 25.9° | 19.3° | 28.3° | 15.1° |
| **IF VGA 11 (8 restarts)** | **1.5°** | **2.9°** | **1.4°** | **1.3°** |
| IF VGA 13 (2 restarts) | 0.1° | 0.0° | 0.0° | 0.2° |

Four of the five VGA-11/13 restarts agree to within 0.3° (−7.3 / 8.1 / −1.9 / −8.3°). What remains is a constant per-channel offset from the splitter and cables, which a one-time calibration can remove. The remaining within-run spread on CH4 (≈6°) is a repeatable phase-vs-RF shape over 2390–2510 MHz, also correctable. Calibration-noise clipping with one noise amplifier stage: 0.1 % at VGA 11, 4–6 % at VGA 13.

## 2. What was ruled out first

The offset (σ 15–25°) persisted through all of the following:

| Hypothesis | Test | Result |
|---|---|---|
| Missing CH0 (4-channel calibration) | CH0 repaired | unchanged |
| Windows host / USB / third-party librtlsdr | same test on the Pi with heimdall | unchanged (Pi: 0 coherence events, convergence ≤ 7 s) |
| ADC clipping by the calibration noise | Kraken gain 0 dB, 0 % clipping | unchanged |
| Calibration noise compressing the array LNA chain | 2nd noise amplifier stage bypassed (−14 dB) | unchanged |
| kraken_doa, lag servo, per-bin EQ, calibration algorithm | heimdall alone, FORCE_RECAL, noise cross-spectrum | calibration internally exact (0 ± 0.3°, coherence 0.997) |
| EFM8 / LO initialisation | RTL re-open without EFM8 init | the RTL re-open alone reproduces the jump |
| Bias-tee load / supply transient | CW 0.2–30 s after noise-off | flat ±0.5° |
| Loop through the external splitter | 30 dB pad at every array input | unchanged |
| R820T image / out-of-band response | CW −15…+15 MHz, 0.2 MHz steps | no in-band response (≥ 24–34 dB, limit of the test) |

## 3. Bare KrakenSDR: same effect, without the array

The KrakenSDR was connected directly to the splitter (s0–s4), with heimdall in standard mode and its own noise source. Each point retunes f → f+5 MHz → f (a new R820T tune and noise calibration). CW −30 dBm, RF gain 14.4 dB, IF VGA 8.

![Per-tune error vs frequency](img/4_tune_scatter.png)

- The per-tune CW phase error grows with frequency: about 5° at 300 MHz and about 23° at 1420 MHz (≈ 41 ps rms if expressed as time). A repeat measurement in the same tune 1 s later agrees to 0.1–0.3°.
- At 1420 MHz this is the same ±20° seen through the array. In `--wideband_2G4` the R820T stays at 1420 MHz for the whole run, so the error shows up as a per-restart offset rather than per-point scatter.

![Level, type and gain](img/5_level_type_gain.png)

- **A — signal level and type (800 MHz).** The CW error is 13–20° at −50/−40 dBm, 7–12° at −30, 2–3° at −20, 0.6° at −10 and 0.3° at 0 dBm. Broadband AWGN (3 MHz) through the same antenna path gives 0.3° already at −20 dBm.
- **B — same RF level, different Kraken RF gain.** 18–28° at 0 dB, 6–9° at 14.4 dB, ≤ 1.1° at 29.7 dB, ≤ 0.9° at 40.2 dB. The controlling quantity is the level at the ADC, not the RF level.
- **C — within one tune.** The error varies smoothly across the band (≈1 MHz-scale structure) and changes shape with each tune. At high gain it collapses to a constant.
- **D — CW vs broadband AWGN (12 tunes per frequency).** The weak CW is off by 4–26°. Strong AWGN through the identical antenna path is within 0.2–0.5° of the internal-noise calibration at every frequency.

Both checks below came out clean: the calibration noise is flat and 35–44 dB above the floor in every channel, and no out-of-band CW leaks into the band.

![Out-of-band map 1420 MHz](img/2_map_1420.png)
![Calibration noise spectra](img/3_noise_spectra.png)

## 4. Root cause: the 8-bit stream is not dithered

Receiver noise in heimdall's IQ stream (port 8091, noise source off, no signal), rms per I/Q rail:

| RF gain | 0–20.7 dB | 29.7 dB | 40.2 dB |
|---|---|---|---|
| 400 MHz | 0.49–0.50 LSB (4–5 codes) | 0.53–0.59 | 0.75–0.93 |
| 1420 MHz | 0.49–0.52 LSB | 0.50–0.55 | 0.53–0.62 |

0.5 LSB rms is what the ±½ LSB rounding of a constant gives: the analogue noise is well below one LSB. Without dither, the quantisation of a weak tone is non-linear and its error depends on the instantaneous tuner state (LO phase, DC offset), which is new after every tune or RTL re-init. Strong or broadband signals dither themselves, so the noise calibration is correct for them. A weak CW, and any weak narrowband emitter in DoA use, sees a different, randomised phase.

![IF VGA sweep](img/6_if_vga.png)

IF VGA sweep at 800 MHz, RF gain 14.4 dB, 6 tunes per step:

| IF VGA | Noise in stream | Per-tune CW error (CH2/3/4/0) | Cal-noise clipping (Kraken's own source) |
|---|---|---|---|
| 8 (default) | 0.5 LSB | 9.6 / 9.6 / 7.3 / 7.0° | 13 % |
| 11 | 1.2 LSB | 0.7 / 0.5 / 0.4 / 0.3° | 21 % |
| 13 | 2.5 LSB | 0.4 / 0.7 / 0.4 / 0.2° | 22 % |
| 15 | 5.8 LSB | 0.8 / 0.5 / 0.7 / 0.4° | 23 % |

![Frequency x VGA](img/8_freq_vga.png)

The fix holds across 300–1600 MHz. At VGA 11 the error is 0.2–1.5° vs 5–24° at VGA 8. At the stock KrakenSDR point (RF 49.6 dB, VGA 8) it is 0.4–1.4°.

Open point: the 0.5 LSB was measured in heimdall's compensated output stream. Whether the RTL2832 output itself is equally undithered, or heimdall's re-quantisation adds to it, was not separated. Raising the IF VGA fixes both, because it raises the noise before the first 8-bit quantiser.

## 5. Recommendations

Status: items 1 and 2 are implemented in heimdall. `--wideband_2G4` starts with IF VGA step 11 (`WB2G4_IF_VGA_MANUAL_IDX` in `config.h`), a `set_if_vga` command now holds across gain changes until the next restart, and the status JSON reports the step in use as `settings.if_vga_index`. The other modes keep step 8. An automatic choice of the step from the measured stream noise is not implemented.

1. **`--wideband_2G4` (and any low RF gain):** run the R820T IF VGA at step 11–12 instead of 8, or better, choose the step at start-up and after every gain change so that the receiver noise in the stream is ≥ 1 LSB rms. Keep the same step for calibration and operation (a VGA change shifts each dongle's phase differently).
2. **`set_gain` currently re-applies the configured VGA step:** a runtime `set_if_vga` override is lost on the next gain change. The chosen step has to survive gain changes.
3. **Calibration noise level:** a higher VGA lifts the calibration noise too. The Array-2400 with one noise amplifier stage clips 0.1 % at VGA 11 and 4–6 % at VGA 13. Keep one stage, with an optional pad for margin.
4. **Validation:** a CW-based phase check must run at an ADC level where the stream is dithered (≥ 1 LSB noise), otherwise it measures this quantisation effect rather than the calibration.

## Data and scripts

Measurement PC `D:\Measurements\5ch_rtl-sdr_MFG_test\a2400\` (scripts `*_pi.py`, data `out_pi\`):

- `avga_20261211_1927.jsonl`: array VGA restarts
- `kvga_20261211_1613.jsonl`: VGA sweep
- `kvga2_20261211_1652.jsonl`: frequency × VGA
- `kfull_20261211_1443\`: tunes and out-of-band maps
- `klvl_20261211_1554.jsonl`: level / type
- `kfine_20261211_1601.jsonl`: gain / in-band shape
- `kext_20261211_1538.jsonl`: CW vs AWGN
