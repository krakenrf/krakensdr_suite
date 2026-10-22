# GNSS receiver (GPS L1 C/A today) + jamming / spoofing monitor (`gnss`)

A software GPS receiver for the KrakenSDR: the L1 C/A signal on 1575.42 MHz
at the VFO's full 2.4 MHz (picking the decoder tunes the VFO and the
receiver there: `fixed_freq_hz`), and with the array a direction for every
satellite, every jammer and a spoofer.

- **Receiver**: acquisition of GPS PRN 1-32 and SBAS PRN 120-158, tracking
  (FLL-assisted Costas PLL, carrier-aided DLL, C/N0), bit and frame sync, the
  LNAV message (ephemeris, clock, TLM / HOW, subframe 4 page 18: ionosphere +
  UTC, parity), pseudoranges, a least-squares position / velocity / time fix
  once a second with DOP and RAIM. Down to ~29 dB-Hz (below: *Weak signals*).
- **Jamming**: what is in the band besides the satellites (which are ~20 dB
  under the receiver's noise and invisible there): power against the
  receiver's floor, the antennas' coherence, narrowband lines, swept and
  pulsed jammers, wideband noise; a talker per jammer (its bearing, its heat
  map while driving: the KrakenSDR finds it); anti-jam.
- **Spoofing**: the checks below, a verdict, events starting with "⚠".

Needs an **active GPS antenna** (or one per array element) powered by the
bias tees: the satellites are at ~-130 dBm. Bearings need coherent mode with
DoA on (every antenna, `kp::Info::multichannel`); the receiver, the fix and the
single-antenna checks also work in independent mode / with DoA off.

## What it shows

- Table (a row per satellite, key = the talker id `G05` / `S122`): state
  (pull-in, tracking, bit sync, frame sync, ephemeris, in fix), C/N0, Doppler,
  azimuth / elevation from its ephemeris, ephemeris issue, pseudorange
  residual, its spoofing flags; details: phase lock, subframes and parity
  errors, ephemeris and orbit, residuals, the spatial signature, findings.
- Facts: Fix, Position (ellipsoid height), Accuracy (HDOP / VDOP / residual
  rms), Velocity, Receiver clock (the oscillator's ppm), Distance from station,
  GPS time (UTC, week, TOW; leap seconds from page 18), PC clock (GPS minus
  this computer), Satellites, Interference, Noise floor, Anti-jam, Jamming,
  Spoofing check, Signal levels.
- Map points (with Plot on map): the fix ("GPS fix") and each satellite's
  **sub-satellite point** (option `sats_map`). The bearing from the station to
  that point is the satellite's azimuth, so the 📡 DF panel's Δ pos column is
  each satellite's DF error against the sky - an array / heading check, and a
  spoofer shows every satellite far off.
- Plot: the band's spectrum over its floor (2.4 MHz, 512 points), the line
  threshold, markers on narrowband jammers (click = that jammer on the map).
- Talkers (packets with their own covariance, `kp::Talker::cov`):
  - each satellite (`G05`, `S122`): its prompt correlator on every antenna over
    50 ms of each second ("separation by code" - nothing of a satellite shows
    in the raw samples), whitened by the antennas' noise + jammer covariance,
    the main eigenvector de-whitened = its steering vector (with a jammer
    leaking into every correlator from its own direction this still gives the
    satellite's - but see *Limits*); label "GPS · az 160° el 20° · 41 dB-Hz";
    avg 10 s, kept 5 min
  - `Jammer` (wideband / swept / pulsed), `CW +150 kHz` (each narrowband line:
    every antenna's FFT bin), `In-band signal` (a weak coherent source under
    the noise - often a spoofer's PRNs together), `Spoofer` (the covariance of
    the satellites that share one signature)
  - UI kinds (kraken_doa.html): `gnss` 🛰 (list Satellite / Direction · C/N0 /
    Captures, Dist + Δ pos from the sub-satellite points) and `jammer` ⚠ / 🎭
- Valid frames (the decoder's state, the Digital squelch): one a second while
  a satellite's data is being read (phase locked > 1 s) or there is a fix -
  under a jammer the satellites are often tracked without a fix.
- Events: "Gnn acquired" only once a channel's pull-in succeeded (a false
  alarm of the search - a strong satellite's cross-correlation, noise - is
  only in the plugin's log), lost, ephemeris, first fix, RAIM, the time-jump
  note below, the monitor's and the spoofing check's.

## Weak signals

The R820T's noise figure at L-band and passive / low antennas put satellites
at 28-35 dB-Hz, where a textbook receiver tracks nothing (before this, the
plugin acquired 2 of 10 such satellites and read no data):

- **Acquisition** (`acq.cpp`): every ms is FFT'd once at the centre and at
  +500 Hz; each 500 Hz coarse Doppler bin = that spectrum shifted by whole kHz
  x the code's, inverse FFT = the 1 ms correlation at every code phase; Kc of
  those are summed coherently in 2 Kc fine bins across the ms (a small DFT -
  the cost grows with Kc, not Kc² as one long FFT per bin), K blocks summed
  non-coherently, Gamma(K) threshold at 1e-4 per search. Passes over the
  untracked PRNs: 8 x 1 ms (strong ones, fast), 8 x 4 ms (~33 dB-Hz), then 8 x
  10 ms over and over (~29 dB-Hz; SBAS 20 x 1 ms). The Doppler range is +-10
  kHz, +-5 kHz once the receiver's oscillator is known - from the first
  satellite with an ephemeris and the station's location (its Doppler is
  known there), else from the fix. A peak within 30 Hz of a whole-kHz offset
  from a tracked satellite 10 dB stronger is taken for its cross-correlation
  (a deep search finds those at -21..-24 dB) and searched again later. Budget
  in 2400-point FFTs per second of input (`cpu`), x6 for a cold start. A
  satellite just lost is searched first near its Doppler (10 ms, +-1 kHz) for
  4 s - meanwhile the passes wait: 30 s held back the satellites a new signal
  brought at other Dopplers; 3+ satellites lost within 2 s (a gap of the whole
  signal) start the passes over with the quick ones; between the deep passes
  (~100 s over the PRNs) a quick 8 x 1 ms sweep runs at least every 30 s.
- **Pull-in**: the FLL compares 5 ms prompt sums for a satellite found under
  37 dB-Hz (1 ms products left ~20-30 Hz rms of frequency noise at 34 dB-Hz),
  1 ms above; while tracking the FLL assist uses 10 ms sums kept to the bit
  edges (1 ms ones left ~7 Hz rms: the PLL never locked under ~35 dB-Hz).
- **Bit sync** by energy: of the 20 possible bit phases the one whose 20 ms
  windows hold no bit edge sums the most (tried every 200 ms over up to 3 s of
  the prompts since the phase lock, the same phase three times). Counting 1
  ms sign changes - the usual way - fails under ~38 dB-Hz.

## Jamming detection

Every 0.25 s of input (`monitor.cpp`), on the raw antennas:

| measure | what it tells |
|---|---|
| band power over the learned floor | any rise (the floor follows a lower level at once, a higher one only while the antennas see noise) |
| antennas' covariance: eigenvalues | receiver noise is independent per antenna, a transmitter isn't: λ1 against the noise eigenvalues = the J/N of the strongest source **without any learned floor**, the number of sources |
| spectrum, 1024 bins (2.3 kHz) | narrowband lines: frequency (to ~0.1 bin), width (within 25 dB of its peak), J/N each |
| envelope spectrum (8 x 8192 samples) | periodic pulses: a sweep through the band (PPD / "car jammer") or pulses, and their rate |
| inside the pulses | the instantaneous frequency's slope (a slow sweep's rate) |
| kurtosis E\|x\|⁴/(E\|x\|²)², clipping | noise 2, CW ~1, pulses more; ADC overload |

Classified as **CW / narrowband** (lines), **swept (chirp)** (periodic
pulses whose spectrum - a comb at the sweep rate - spans the band, or a
slope), **pulsed** (periodic pulses bunched around a carrier), **wideband
noise** (excess power, flat), **in-band signal** (a coherent source -6..0 dB
under the noise). A kind changes only after 3 evaluations in a row. "Jamming"
combines it with the satellites: ⚠ JAMMED at J/N >= +10 dB or C/N0 down >= 6
dB on every satellite. Events: "⚠ JAMMING in the GPS band: ...", "Interference
now ...", "Interference ended after N s".

**Anti-jam** (option `anti_jam`, on): narrowband lines (J/N > -8 dB,
narrower than 30 kHz) are **notched out of every antenna with the same
filter** (a complex single-pole notch per line, ~15 kHz wide) - the
satellites' phases across the array stay as they were, and it works with one
antenna too; interference above the noise after that (J/N > +3 dB for 1 s)
turns on **power inversion** for the tracking stream (the array's nulls on
it: w = R⁻¹e₀, antenna 0's gain kept; off again under -3 dB for 2 s). On the
test scenes every satellite stayed tracked under a +20-25 dB jammer.

The noise source: heimdall's calibration bursts (and the moments after a
retune) are broadband noise, not the antennas - kraken_doa tells the plugins
(`kp::Host::calibrating()`, wire CAL): the monitor skips them and the
tracking loops coast through them (code and carrier carried on, no lock
lost, no bits).

## Spoofing checks

`spoof.cpp`, once a second. Each finding has a weight; the verdict is "no
signs of spoofing" (0), "suspicious" (1-2), "⚠ SPOOFING LIKELY" (3+). A
finding stays 15 s after it was last seen; its event says what was found.

| check | weight | how |
|---|---|---|
| **one direction** | 3-4 | each satellite's spatial signature u (main eigenvector of its de-spread covariance, ~30 s): a terrestrial spoofer sends every PRN from one antenna, so its PRNs share one u - \|u_i^H u_j\|² >= 0.9 for 3 satellites whose ephemeris directions are >= 25° apart (4 when the sky isn't known yet). **Needs neither the array's geometry nor its calibration**: a per-antenna phase / gain error multiplies every u alike and cancels. Satellites whose signature a jammer's leak would dominate are left out |
| two signals of one PRN | 2-3 | now and then a search of a tracked PRN with its code phase masked out (+-4 samples, +-1.5 kHz): another peak within 18 dB (its own correlation sidelobes are -24 dB) that is no cross-correlation of a far stronger PRN = the genuine and a counterfeit signal at once |
| position | 3 | the fix more than the "Position check" option (300 m; at least 30 HDOP-metres) from the station's location (Station Information) for 3 s |
| below the horizon | 3 | a satellite received at > 30 dB-Hz although its ephemeris puts it under -5° elevation |
| Doppler | 1-2 | Doppler residuals > 25 Hz after the velocity + clock-drift fit |
| RAIM / residuals | 1-2 | a satellite left out by RAIM; pseudorange residuals > 60 m rms |
| transmit time / clock jumps | 2 | a tracked satellite's TOW not where its own clock says; GPS time between fixes not advancing with the sample clock (> 50 us); the oscillator drift jumping > 0.05 ppm/s. Jumps of whole seconds are one finding ("replay": a replayed / meaconing signal, or a recording looping). Only across a satellite tracked all the while. (Satellites whose transmit times are > 0.1 s from the others' - they kept a time from before such a jump - are left out of the fix until their next subframe; the group confirmed by a subframe most recently stays) |
| PC clock | 2 | GPS time vs this computer's clock > 2 s (option `pc_clock`; off for recordings) |
| C/N0 | 1 | 3+ satellites above 53 dB-Hz; 6+ satellites within 0.8 dB of each other |
| levels together | 1 | the satellites' C/N0 rising and falling together (r > 0.7 over 40 s, detrended, clipped to +-3 dB), only over the seconds every one of them was tracked steadily - 5 s after its acquisition, not the last 6 s before a loss - and not within -4..+8 s of a second where most satellites were lost or 3 dB down at once (a gap of the whole signal - a looping recording, a blockage - drops every level together: the C/N0-drop check reports that; it made the clean looped open sky of the debug playback "SPOOFING LIKELY") |
| ephemeris | 2 | an ephemeris changed without a new issue of data |
| in-band signal | 1 | a weak coherent source in the band (coherent J/N <= +3 dB) while 4+ satellites are tracked |

Satellites at high elevation have little azimuth on a horizontal array (their
phases across it shrink with cos el): their bearings mean little; the
signature test leaves pairs close in the sky out by their ephemeris.

## Options

| key | default | |
|---|---|---|
| `band` | auto | the band the VFO sits on: auto (the band the VFO is in, else L1 1575.42 MHz), L1, B1I (BeiDou 1561.098 MHz), G1 (GLONASS channels k = -2..+1, 1601.719 MHz), L5 (NavIC 1176.45 MHz) - the plugin asks the host to tune there |
| `anti_jam` | 1 | notches + power inversion (above) |
| `gps`, `gal`, `bds`, `qzss`, `glo`, `irn` | 1 | search that system's satellites (only GPS is decoded so far; the others need their code / message modules) |
| `sbas` | 1 | also search SBAS PRN 120-158 (tracked, C/N0, bearing; their data isn't decoded) |
| `pc_clock` | 1 | the PC clock check (turn off for recordings / the debug playback) |
| `sats_map` | 1 | the sub-satellite points on the map |
| `pos_tol` | 300 | the position check's distance (m) |
| `cpu` | 1 | 0: 8 channels, 700 FFT/s of search; 1: 12, 1500; 2: 16, 5000 (x6 for a cold start) |

## Files

`gnss.hpp` constants, the systems and satellite keys / names (G05, S122,
E11, C30, J01, R07, I05), WGS 84 · `signals.cpp` the signal table (every
system's L1 / B1I / G1 / L5 signals: carrier, code, period, modulation),
the bands, the code, per-signal tuning and self-test registries ·
`codes_gps.cpp` GPS C/A + SBAS codes (IS-GPS-200 Table 3-Ia / RTCA DO-229
G2 delays) + their self-test · `replica.cpp` band-limited replica tables
(BOC(1,1) / BPSK(2) at +-1.2 MHz; complex ones for a carrier off the VFO's
centre) · `eph.cpp` ephemerides of every system (Kepler incl. CNAV-type
terms, BeiDou GEO, GLONASS Runge-Kutta, SBAS ECEF states), system times,
Klobuchar, troposphere · `navdec.cpp` the navigation decoder interface +
registry (shared ephemerides / almanacs / time relations, a module's own
state, spoofing hints) + the stand-in of a signal with short symbols and no
decoder (SBAS today: finds its 2 ms symbols' phase by energy, so the
tracking's sums keep to them) · `nav_lnav.cpp` GPS / QZSS LNAV (L1 C/A and
L1C/B): parity / fields / encoder, bit + frame sync, ephemeris collector,
the week's turn, a hook for a system's own subframe 4 / 5 pages · `acq.cpp`
parallel code-phase search (pffft, any code period, 1-10 periods coherent) ·
`receiver.cpp` rings, notches, antenna covariance + power inversion,
tracking (hard chips and band-limited, secondary codes synced and wiped,
the phase lock's limit scaled to short sums), acquisition scheduling over
the band's signals (passes 8 x 1 / 8 x 4 / 8 x 10 ms, priority
re-acquisition near the last Doppler, the second-signal search; GPS + SBAS
keep the GPS receiver's scheduler, other signals get their own search lists
sharing the budget while they have something to search, and searches aided
by an ephemeris / almanac or the same satellite on another signal - a
satellite under the horizon of the receiver's own fix skipped, every 4th
time searched blind anyway, two narrow misses in a row then blind), the
captures (every antenna's prompt) ·
`pvt.cpp` least squares with a receiver clock per system, DOP, RAIM,
velocity, outside corrections (`MeasCorrReg`; `pvt_gps.cpp` the GPS-only
solver) · `monitor.cpp` the band ·
`spoof.cpp` the checks · `linalg.hpp` Hermitian Jacobi / solve ·
`decoder.cpp` the plugin · `tools/gnss_gen.cpp` the test scenes ·
`tools/testsignals.json` the debug playback's entries. Self-tests (ICD
check values): `GNSS_SELFTEST=1 decoder --file ...` prints them to stderr.
A new system is added as new files only (its codes, its navigation
decoder, its tuning through `SigTuneReg`) - the registration patterns are
in the headers of `signals.hpp` and `navdec.hpp`.

`tools/gnss_gen.cpp OUT.cu8 --lat L --lon L [options]`: every antenna of
kraken_doa's UCA (cu8 sample-major + .json sidecar), a synthetic constellation
with real LNAV (or `--sky NAME:az:el[:cn0],...`: satellites placed at those
directions from the station, orbits built through them with their system's
constants; NAME as the plugin names satellites - G05, E11, C30, J02, S122, R07 /
Rk+3, I05 - or a bare GPS PRN), `--band L1|B1I|G1|L5` (`--rf HZ` to centre it
elsewhere), transmit times from the satellite clocks, Earth rotation,
ionosphere / troposphere, the receiver oscillator (`--clock-ppm`), `--jammer
cw|chirp|noise|pulse` (`--jam-bearing`, `--jam-jnr`, `--jam-at`, `--jam-freq`,
`--jam-sweep-mhz`, `--jam-period-us`), `--spoofer` (`--spoof-bearing`,
`--spoof-db`, `--spoof-north/-east`, `--spoof-at`, `--spoof-sys SYS,...`,
`--no-genuine`). Each system's signals come from a module `tools/gen_<sys>.hpp`
(the interface: `tools/gen_core.hpp`; GPS L1 C/A + LNAV is `gen_gps.hpp`); the
generator is one translation unit that includes the plugin's sources (as the
debug playback compiles generators).

## Tests (2026-10-21, Windows PC; offline `decoder --file ... --channels 5 --uca 0.08`)

| test | result |
|---|---|
| gps-sdr-sim (MIT, built in the job scratch as an independent reference), real broadcast ephemeris `brdc0010.22n`, Tokyo, 45 s, 11 satellites 40-49 dB-Hz, one antenna | all 11 acquired in 1.4 s, 10 ephemerides, fix at 37 s 1.5 m from the true position (HDOP 0.9), height -2 m (gps-sdr-sim simulates no troposphere, the decoder removes one), azimuth / elevation as gps-sdr-sim printed them |
| weak sky (generator, 10 satellites 28-35 dB-Hz, one antenna, 75 s) | 6 acquired (32-33 dB-Hz within 8 s, 27-29 dB-Hz at 27 / 49 s), phase lock 0.7-0.9, first fix at 40 s 5 m from the truth (5 satellites by 51 s), clock +0.300 ppm. Before the *Weak signals* work: 2 acquired, no data, no fix. The same at 5 antennas, 28 s: 5 acquired in 9 s |
| open sky (generator, 10 satellites 37-44 dB-Hz, oscillator +0.3 ppm) | fix at 22 s 2 m from the truth, height 30 vs 30 m, clock +0.300 ppm, every bearing within 0.2° (satellites 8-56° elevation) |
| placed sky (9 satellites, `--sky`) | decoded az / el = the requested ones, bearings 339.9 / 319.9 / 259.9 / 200.1 / 149.9 / 100.0 / 59.9 / 19.9° (requested 340 / 320 / 260 / 200 / 150 / 100 / 60 / 20); the satellite at 75° elevation: no usable azimuth (flat MUSIC spectrum) |
| the placed sky looped twice (two satellites near 0 Hz Doppler stay locked through the seam) | 7 lost and re-acquired within 0.3 s; at 36 s (their first subframe) "G14, G31: transmit time +26.0 s off the other satellites' - left out", the fix continues with 9; verdict "suspicious: GPS time jumped -26.0 s ... or a recording looping" (before: no fix for ~20 s of every loop, and "SPOOFING LIKELY" with "levels together") |
| CW jammer +150 kHz, J/N +20 / +25 dB, from 120° | CW, J/N +20.1 / +25.1 dB, `CW +150 kHz` at 120.0°, notched (no power inversion needed), satellites tracked, their bearings within 0.3°, no spoofing alarm |
| swept jammer (16 MHz / 9 us), J/N +20 dB, from 230° | swept (chirp), every 9.0 us, J/N +19.8 dB, `Jammer` at 230.0°, anti-jam on, every satellite tracked; bearings: those well away from the jammer within 0.2-2°, the ones within the array's beam around it a few degrees towards it (*Limits*) |
| wideband noise J/N +15 dB from 60° / pulsed (10 us every 50 us) +15 dB from 300° | wideband noise +14.7 dB, `Jammer` 60.0° / pulsed, every 50.2 us, +14.5 dB, 300.0° |
| spoofer at 300°, every PRN +6 dB, fake position 3 km north, genuine satellites present | "one direction" at 5 s (signatures 1.00 alike, the sky says 10°+ apart) -> SPOOFING LIKELY; every PRN and `Spoofer` at 300.0°; the genuine G02 found as a second signal (-13.8 chips); uniform C/N0; in-band signal J/N -3.3 dB at 299.8°; the fix 3.0 km north -> "the fix is 3.0 km from the station's location". The debug playback's spoofer scene (another sky), looped twice: all 9 PRNs from one direction, G05 300.8°, second signals of G02 / G05 |
| the debug playback's CW scene x 3, then its chirp scene x 4 (the playback switching entries) | after the switch the satellites the chirp scene has at other Dopplers are found 9-12 s later (they sit 30° from the jammer, in the null's skirt); before the 4 s re-search limit 34-37 s, in the e2e run never |
| noise only | nothing (0 events; 0 of 832 searches of every kind over the threshold, the highest 0.95 of it) |
| debug playback catalogue through `make_testsignal.py` | 4 entries, 240 / 624 MB, 6-20 s to generate here |
| end to end: the 4 entries through a TEST kraken_doa's debug playback (other ports, the live stack untouched), station set, 70-90 s each | 24 / 24 expect rows: open sky / CW / spoofer 0.0-0.2° off, the chirp's Jammer 0.0, G21 +0.6, G29 +3.9° (tolerance 5); the fix held through every loop seam (3D, 7-9 satellites; the 26 s-off satellites left out), open sky ends "suspicious: GPS time jumped" (a loop), the spoofer SPOOFING LIKELY (all 9 PRNs from one direction, the fix 3 km off), the decoder "receiving" from 3-5 s in every scene, no crash, no dropped samples; plugin 5.6-10 % of a core, kraken_doa ~20 %. The first run (before the *Weak signals* work) passed too, but lost the fix ~20 s per loop, called the looped open sky SPOOFING LIKELY and had no valid frames under jamming - the fixes above |

CPU (this PC, Ryzen 9 9950X3D, 5 antennas, 10 satellites): the plugin's own
work ~5 % of a core (tracking 2.1 %, search 1.6 %, monitor 0.8 %, sample
rings 0.6 %); end to end the plugin process 5.6-10 % (the most under the CW
jammer, with the searches restarting at every loop seam; kraken_doa ~20 % for
the playback); expect ~3-4x that on a Raspberry Pi 5 core, plus kraken_doa's 48
MB/s of every antenna on the pipe (as with ism / adsb / lora).

## Limits

- A satellite inside the array's beam around a strong **swept** jammer reads
  a few degrees towards it: with the 0.08 m test array (beam ~70° wide) and a
  +20 dB chirp, the satellites 30° either side came out 2-8° off (a noise
  jammer at the same place: 0.5°). The prompts then hold a satellite x jammer
  cross term (the chirp's lines, 1000 / 9 kHz apart, fall on whole kHz from
  the carrier). Tried without effect: whitening by the same code 511 chips
  off its peak (a "far" correlator - it also caught the other spoofed PRNs'
  code sidelobes and pulled a spoofed satellite 6° off), averaging the
  captures before the eigenvector, fitting the jammer's power in the prompts
  themselves. Satellites away from the jammer and the jammer's own bearing
  are right; the debug playback's chirp entry checks those. Satellites that
  close to the jammer are also attenuated by the anti-jam null (this array's
  null is wide): they take longer to re-acquire
- Satellites near the zenith have no usable azimuth on a horizontal array
  (their phases shrink with cos el)
- Weak satellites need time: ~30 dB-Hz is found by the deep search (8 x 10 ms)
  in one pass over the PRNs (~30 s at the normal budget), then 30 s of
  subframes for the ephemeris
- Not done: SBAS message decoding (no SBAS positions / corrections), other
  GNSS (the receiver core handles Galileo E1, BeiDou B1C / B1I, GLONASS
  L1OF, QZSS, NavIC already - their codes and navigation decoders are not
  in yet, so it searches GPS + SBAS only), GPS almanac pages (GPS searches
  stay blind; the other systems' searches use an almanac once a decoder
  provides one); not yet tried on the live array (it needs GPS antennas) -
  expect the R820T's noise figure at L-band to cost a few dB of C/N0 against
  a dedicated receiver

## Sources

IS-GPS-200 (public: signal, codes, LNAV, orbit / clock algorithms,
Klobuchar); RTCA DO-229 SBAS G2 delays (as published in open-source
receivers' tables). gps-sdr-sim (Takuji Ebinuma, MIT) only as an independent
test signal source, not in the repository.
