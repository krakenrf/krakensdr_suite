# Beamformer

One `Beamformer` per VFO (`src/signal_processing/beamformer.cpp`), run by the
pipeline after MUSIC in coherent mode. Its output replaces the listened-to
channel for audio, decoders, Voice to Text and the recorder.

| Mode | What |
|---|---|
| `DAS` | phases aligned at the centre frequency, mean of the antennas |
| `FREQ_DAS` | the same per bin of 256-point frames: wide VFOs, big arrays |
| `MVDR` | weights from the VFO's own covariance: also nulls interferers |
| `DIVERSITY` | the antenna with the best SNR, no combining |

## Rules

- **A steered signal keeps its level in every mode.** DAS and FREQ_DAS were
  sums: 14 dB louder with five antennas than MVDR or no beamforming.
- **The beam steers with MUSIC's own model**: x, y and z of a custom array,
  the elevation of the peak, the array calibration's cable delays.
- **Steering comes from `MUSICProcessor::getSteering`**, not from the bearing
  shown: a closed squelch holds the shown DoA, and the squelch (and the
  Digital squelch's decoder) hears only what the beam lets through. A held
  frame moves the beam when its eigenvalues say there is a signal, never on
  noise. Digital squelch: only while closed; open, the beam follows the
  confirmed samples.
- **Two frames of angles.** Inside: the array's own. Outside
  (`beamforming_status.steering_angle`, the type 4 message,
  `STEERING_ANGLE:`): the DoA spectrum's, `ARRAY_OFFSET` included. The page
  turns those into the angles of Display > DOA Angles (`binDoaShown`).
- **The squelch's 0 dB** (`FFTProcessor::beam_floor_db`, also the overlay's):
  the beam spectrum's 10th percentile, or where it is lower the tuners' own
  noise (`nfloor::bin_noise_db`) x the sum of |weight|^2 x the decimator's
  gain (SAMPLE_RATE / bandwidth)^2. A tuner without a spectrum counts as the
  mean of those with one (`DIVERSITY` may be on any antenna).
- FREQ_DAS keeps up to 255 samples between blocks: dropped when `stream_pos`
  does not go on where it ended.

## Measured 2026-12-25 (audit; before -> after)

SNR over one antenna, five antennas (7.0 dB is the most there is):

| | DAS | MVDR |
|---|---|---|
| UCA 3-8, ULA 2-8, flat custom, cable delays, 2.4 MHz VFO | full gain, within 0.3 dB | the same |
| 3D array, signal 20 degrees up | 6.0 -> 7.0 | 1.0 -> 6.9 |
| 40 degrees up | 1.6 -> 7.0 | -7.7 -> 6.8 |
| 60 degrees up | -10.5 -> 7.0 | -26.3 -> 6.9 |

The highest squelch level that a signal of the same strength opens (NBFM VFO,
simulated; one antenna / beam before / beam after):

| Signal | dB |
|---|---|
| fills 12.5 kHz | 30 / 6 / 37 |
| fills 200 kHz | 27 / 8 / 34 |
| voice in 12.5 kHz | 40 / 43 / 48 |
| noise only | 5 / 5 / 5 |

## Limits

- The beam goes to the highest MUSIC peak, not to the strongest signal.
- The SNR boost shown compares two spectra's peak over their own percentile:
  near 0 for a signal that fills the VFO.

## Tests

`tools/beamformer_test.cpp` (suite `unit`): gain and level of every mode on
simulated arrays. Suite `beamformer`: kraken_doa on the fake heimdall
(gain, squelch, Digital squelch, array offset, manual steering, 3D). Suite
`page`, group `beam`: the angles shown and typed.
