# GNSS receiver (GPS, Galileo, GLONASS, BeiDou, QZSS, SBAS, NavIC) + jamming / spoofing monitor (`gnss`)

A software GNSS receiver for the KrakenSDR: one band at a time at the VFO's
full 2.4 MHz (picking the decoder tunes the VFO and the receiver to L1
1575.42 MHz: `fixed_freq_hz`; the `band` option moves it to BeiDou B1I,
GLONASS G1 or NavIC L5), and with the array a direction for every satellite,
every jammer and a spoofer.

- **Receiver**: acquisition, tracking (FLL-assisted Costas PLL, carrier-aided
  DLL, C/N0; hard chips or band-limited replicas, secondary codes synced and
  wiped), each system's navigation message, pseudoranges, a least-squares
  position / velocity / time fix once a second with a receiver clock per
  system, DOP and RAIM. GPS L1 C/A down to ~29 dB-Hz (*Weak signals*).
- **Systems** (each section below): GPS L1 C/A + L1C, **GLONASS L1OF**,
  **BeiDou B1I** and **B1C**, **QZSS** L1C/A / L1C/B / L1S / L1C, **SBAS** L1
  (messages decoded, corrections in the fix on request), **NavIC** L5 SPS and
  NVS-01's L1 SPS, **Galileo E1** (I/NAV + OSNMA authentication).
- **Jamming**: what is in the band besides the satellites (which are ~20 dB
  under the receiver's noise and invisible there): power against the
  receiver's floor, the antennas' coherence, narrowband lines, swept and
  pulsed jammers, wideband noise, DME / TACAN pulses on L5; a talker per
  jammer (its bearing, its heat map while driving: the KrakenSDR finds it);
  anti-jam.
- **Spoofing**: the checks below (generic ones for every system, each
  system's own), a verdict, events starting with "⚠".

Needs an **active GNSS antenna** (or one per array element) powered by the
bias tees: the satellites are at ~-130 dBm. Bearings need coherent mode with
DoA on (every antenna, `kp::Info::multichannel`); the receiver, the fix and the
single-antenna checks also work in independent mode / with DoA off.

## Systems and bands

One band per tuning (the VFO's 2.4 MHz); `band` = auto stays on the band the
VFO is on (L1 when it is on none), another value retunes the receiver there
once. The event says "Retune to ... asked", and "Tuned to ..." only once the
samples come at that RF: kraken_doa may refuse a retune (2 s after the last,
or its own checks) without the plugin hearing of it, so it asks again every
5 s, 3 times in all, then reports "The receiver didn't retune to ...".

| band | centre | signals | messages | system option |
|---|---|---|---|---|
| `L1` | 1575.42 MHz | GPS L1 C/A + L1C, Galileo E1-B / E1-C, SBAS L1 (PRN 120-158), QZSS L1C/A / L1C/B / L1S / L1C, BeiDou B1C, NavIC L1 SPS (NVS-01) | LNAV, CNAV-2, I/NAV + OSNMA, SBAS, LNAV + QZSS pages, SLAS, B-CNAV1, NavIC L1 | `gps`, `gal`, `sbas`, `qzss`, `l1c`, `bds`, `irn` |
| `B1I` | 1561.098 MHz | BeiDou B1I (D1 MEO / IGSO, D2 GEO) | D1 / D2 | `bds` |
| `G1` | 1601.719 MHz (`glo_window`: 4 FDMA channels) | GLONASS L1OF | GLONASS strings | `glo` |
| `L5` | 1176.45 MHz | NavIC L5 SPS | NavIC L5 | `irn` |

Satellite keys / talker ids: `G05` (GPS), `E11` (Galileo), `S122` (SBAS), `J02` (QZSS: PRN
194; an L1C/B one under its C/A number, an L1S channel under its satellite's),
`C19` (BeiDou), `R09` / `Rk-2` (GLONASS: its slot, or its FDMA channel until
string 4 names the slot), `I10` (NavIC). A satellite's second signal has a
table row and map point of its own, `G05-L1C` / `J02-L1S`, but no talker of its
own: the talker is the satellite's (its ranging signal's signature; a second
signal tracked alone reports under the satellite's id).

## What it shows

- Table (a row per satellite, key = the talker id, from its phase lock on - a
  search's find in pull-in shows none): state (tracking, bit sync, frame
  sync, ephemeris, in fix, UNHEALTHY), C/N0,
  Doppler, azimuth / elevation from its ephemeris, ephemeris issue,
  pseudorange residual, its spoofing flags; details: phase lock, subframes and
  parity / FEC errors, ephemeris and orbit, residuals, the spatial signature,
  findings, and each system's own (below).
- Facts: Fix, Position (ellipsoid height), Accuracy (HDOP / VDOP / residual
  rms), Velocity, Receiver clock (the oscillator's ppm, each system's time
  against GPS's as the fix measures it - "BeiDou - GPS time +x ns" = BeiDou
  time minus GPS time, the receiver's group-delay differences included;
  Galileo's beside the broadcast GGTO, BeiDou's / NavIC's beside theirs), Distance from station, GPS time (UTC, week, TOW; the leap
  seconds from GPS page 18, else another system's UTC message), PC clock (GPS
  minus this computer), Satellites (tracked per system, with an ephemeris),
  Signals, Array (which tuners receive the satellites - *Which tuners
  receive*), Interference, Noise floor (band power over the floor; the
  strongest coherent source's J/N on 2+ antennas, "no coherent source" when
  none is measurable; kurtosis), Anti-jam, Jamming, Spoofing check,
  Signal levels (a fact that drops out - OSNMA's when its condition ends or
  `osnma` goes off, a lost fix's, the zenith one with one antenna - is
  cleared). Beside other systems (*Every check, every system*): C/N0
  per system, Systems' own fixes (each system's distance from the station /
  its ranges' spread), System times (each system's offset to the reference
  and to the broadcast one), Time (station's position) (no fix: the time,
  residuals and oscillator at the station's location), Satellites on two
  signals (C/A vs L1C / L1S agreement).
- Map points (with Plot on map): the fix and each satellite's **sub-satellite
  point** (option `sats_map`). The bearing from the station to that point is
  the satellite's azimuth, so the 📡 DF panel's Δ pos column is each
  satellite's DF error against the sky - an array / heading check (the GEOs
  of SBAS, BeiDou, QZSS and NavIC are fixed references), and a spoofer shows
  every satellite far off.
- Plot: the band's spectrum over its floor (2.4 MHz, 512 points), the line
  threshold, markers on narrowband jammers (click = that jammer on the map).
- Talkers (packets with their own covariance, `kp::Talker::cov`):
  - each satellite: its prompt correlator on every antenna over 50 ms of each
    second ("separation by code" - nothing of a satellite shows in the raw
    samples), whitened by the antennas' noise + jammer covariance, the main
    eigenvector de-whitened = its steering vector (with a jammer leaking into
    every correlator from its own direction this still gives the satellite's
    - but see *Limits*); label "GPS · az 160° el 20° · 41 dB-Hz"; avg 10 s,
    kept 5 min; none for a satellite too near the zenith for its bearing
    (*Near the zenith*, below)
  - `Jammer` (wideband / swept / pulsed), `CW +150 kHz` (each narrowband line:
    every antenna's FFT bin), `In-band signal` (a weak coherent source under
    the noise - often a spoofer's PRNs together), `Spoofer` (the covariance of
    the satellites that share one signature), `DME/TACAN 1176 MHz` (L5)
  - UI kinds (kraken_doa.html, the 📡 DF panel): `gnss` (a satellite icon) for every system's
    satellites (list Satellite / System · direction · C/N0 / Captures, Dist +
    Δ pos from the sub-satellite points; sorted by system - GPS, Galileo,
    BeiDou, GLONASS, QZSS, NavIC, SBAS - then number, the system letter in its
    colour), `beacon` (an antenna) for the DME / TACAN stations, `jammer` (a warning sign) for the
    rest; a list of only this plugin's talkers keeps the satellites' columns
    and order, its jammers / spoofer / DME after the satellites. On the 🗺 Map
    each sub-satellite point is a satellite (body in the VFO's colour, panels
    in the system's), its altitude in km - ONE point per satellite, id = its
    talker's (the DF panel's Δ pos): a second signal (L1C, L1S) has a row
    `G05-L1C` of its own only while its ranging signal is tracked too; tracked
    alone it stands for the satellite (row, talker and point `J02`)
- **Near the zenith** (option `zenith`; `Spoof::azimuth_error`,
  `zenith_of`, `horizon_fit`): kraken_doa's MUSIC steers a horizontal array
  (UCA / ULA) in azimuth only, and a satellite at elevation el reaches it
  like a horizon source on the array shrunk by cos el - from some elevation
  on another azimuth fits that better than its own, mostly the opposite one
  (in the tests J02 at 75° read 0.5° for its 170°, G14 at 75° 170° off); on
  a line array the error near its axis grows with el. Such a satellite's
  talker is held back (`talker_forget` when it crosses): no bearing in the 📡
  DF list or on the map, its table row says "Bearing (DoA): none: at 75°
  elevation, this array's azimuth-only bearing would be 170° off", the fact
  "DoA near the zenith" names the rule and the satellites held back (one no
  longer tracked leaves the list 10 s later); its
  signature still takes part in the spoofing checks. Held back rather than
  published with a "no azimuth" note: a talker carries its covariance and
  kraken_doa draws a bearing from it whatever its label says. Which ones
  (`zenith` auto):
  - with the array's geometry fitted on the satellites (the direction check's
    fit: antenna positions + their phase offsets, 6+ satellites above 10°,
    *Spoofing checks*; the last good one kept 5 min): EACH satellite by its
    own direction - the azimuth-only spectrum of a source there on that
    array (its phase offsets included, 1° grid, a line array's mirror tie
    counted as right) peaks > 10° from its azimuth (back under 7°), or it is
    above 80°. Unless its signature fits a source at the horizon on that
    array (>= 0.8 of a perfect fit) where the array can tell (its genuine
    satellites above the limit fit <= 0.6: the 0.08 m UCA's 0.19, not the 4 x
    0.08 m's 1.00): a spoofer's copy of a high satellite keeps its bearing -
    the spoofer's
  - without a fit: above 70° (back under 68°)
  - `zenith` 40-80: above that (2° hysteresis); 90 = off

  The elevation from the satellite's ephemeris, else an almanac. Before either
  (the first ~20-40 s; a 10 s looped playback never gets one) the satellite is
  judged by its signature alone: nearly in phase on every antenna -
  \|sum u\|² / (M sum \|u\|²) >= 0.5, the phases shrinking with cos el
  (heimdall calibrates them) - is near the zenith of a planar array (~65° on
  the 0.08 m UCA, its limit 66°): held until its direction is known; anything
  else is published. In the regression's 10 s jammer scenes and weak sky that
  held exactly the satellites above 66° (G30 83.6°, G28 69.4°, G21 71.3°, G28
  75.6°, G27 75.3° - their bearings had come out 160-185° wrong) and none
  below (G17 at 62°); a line array's broadside satellites wait too (in phase
  at any elevation), a larger array's satellites between its limit and ~70°
  are published (0.12 m: limit 40°, in phase from ~73°). Holding every
  satellite without a direction instead left those scenes without a single
  satellite bearing. The fact also gives `zenith_of`: the highest elevation
  (2° steps, <= 80) up to which every azimuth (every 1°: every 3° missed 4 x
  0.08 m's worst ones - 12° then) is right on the fitted array. At L1 (the
  self-test checks 5 x 0.06 / 0.08 / 0.12 m, 4 x 0.08 m, 0.08 m with +-3° and
  a 2-antenna line: 10° - its MUSIC peak at az 90° is el off, exactly; a
  model taking every grid point within 0.1 % of the maximum reads 14°, the
  line's pattern being flat there; a numpy copy, `.tmp\av\zen6.py` of the
  job):

  | UCA | every azimuth right up to | with +-3° / +-10° phase offsets |
  |---|---|---|
  | 5 x 0.06 m | 80° (the cap) | 80° / 70° |
  | 5 x 0.08 m (0.5 lambda spacing) | 66° | 64° / 62° |
  | 5 x 0.10 m | 52° | 52° / 50° |
  | 5 x 0.12 m | 40° | 38° / 34° |
  | 4 x 0.06 m | 70° | 68° / 64° |
  | 4 x 0.08 m | 10° | 6° / fails at the horizon (a calibration matter) |
  | 7 x 0.10 m | 60° | 58° / 56° |
  | 8 x 0.15 m | 42° | 40° / 40° |

  Tests (5 x 0.08 m): the Tokyo sky of 18 - fitted on 12 satellites, J02 at
  75° never published (in phase on every antenna until its direction is
  known, then above the limit; before the in-phase rule 19 packets 170° off
  in its first 20 s), G06 at 65° (300.1°, truth 300) from its ephemeris at
  32 s (in phase just over 0.5 before it), every other bearing unchanged; the
  regression's placed sky: G14 at 75° never published (before: 21 s, 170°
  off), its 10 s jammer scenes and weak sky: the satellites above 66° no
  longer published, nothing else changed; the QZSS spoofer (75 s, no fit: the spoofed
  satellites spoil it): J02 at 75° held back by the 70° rule; the playback
  entry `gnss-qzss-spoofer` (its J02 at 70.0°, the spoofer's at 300°): kept,
  its row met offline.
- Valid frames (the decoder's state, the Digital squelch): one a second while
  a satellite's data is being read (phase locked > 1 s) or there is a fix -
  under a jammer the satellites are often tracked without a fix.
- Events: "Gnn acquired" only once a channel's pull-in succeeded (a false
  alarm of the search - a strong satellite's cross-correlation, noise - is
  only in the plugin's log), lost, ephemeris, first fix, RAIM, the time-jump
  note below, the monitor's and the spoofing check's, each system's (alerts,
  text messages, health).

## Weak signals

The R820T's noise figure at L-band and passive / low antennas put satellites
at 28-35 dB-Hz, where a textbook receiver tracks nothing (before this, the
plugin acquired 2 of 10 such GPS satellites and read no data):

- **Acquisition** (`acq.cpp`): every ms is FFT'd once at the centre and at
  +500 Hz; each 500 Hz coarse Doppler bin = that spectrum shifted by whole kHz
  x the code's, inverse FFT = the 1 ms correlation at every code phase; Kc of
  those are summed coherently in 2 Kc fine bins across the ms (a small DFT -
  the cost grows with Kc, not Kc² as one long FFT per bin), K blocks summed
  non-coherently, Gamma(K) threshold at 1e-4 per search. Passes over the
  untracked PRNs: 8 x 1 ms (strong ones, fast), 8 x 4 ms (~33 dB-Hz), then 8 x
  10 ms over and over (~29 dB-Hz; SBAS 20 x 1 ms); a longer code takes as many
  of its periods as give the same integration time. The Doppler range is +-10
  kHz, +-5 kHz once the receiver's oscillator is known - from the first
  satellite with an ephemeris and the station's location (its Doppler is
  known there), else from the fix. A peak within 30 Hz of a whole-kHz offset
  from a tracked C/A-family satellite 10 dB stronger is taken for its
  cross-correlation (a deep search finds those at -21..-24 dB) and searched
  again later; other codes: their predicted cross-correlation. Budget in
  2400-point FFTs per second of input (`cpu`), x6 for a cold start. A
  satellite just lost is searched first near its Doppler (10 ms, +-1 kHz) for
  4 s - meanwhile the passes wait: 30 s held back the satellites a new signal
  brought at other Dopplers; 3+ satellites lost within 2 s (a gap of the whole
  signal) start the passes over with the quick ones; between the deep passes
  (~100 s over the PRNs) a quick 8 x 1 ms sweep runs at least every 30 s.
  Systems other than GPS + SBAS have search lists of their own sharing the
  budget, aided by an ephemeris / almanac or the same satellite on another
  signal (a satellite under the horizon of the receiver's own fix skipped,
  every 4th time searched blind anyway). GPS's own list keeps the GPS
  receiver's whole budget beside them (at its share the systems searched where
  none are in view cost GPS its cold start), the others get their shares of
  it on top.
- **Channels**: the `cpu` option's 8 / 12 / 16 (lowered: the channels over it
  released at once, a GEO / second signal past its slots first, then from the
  system most over its share its weakest without an ephemeris, else its
  lowest), + up to 3 SBAS GEOs beside
  them (never the others' to take, also with every slot busy; never more than
  3, never in one of the others - a sky over New Zealand has 7 GEOs above the
  horizon and they held 4 of the 12 slots while ranging satellites at 47
  dB-Hz waited; a 4th GEO replaces a silent or 6 dB weaker one, never the
  one whose corrections the fix uses). A ranging satellite that gives the
  fix nothing - its ephemeris says unhealthy, or it has decoded no time in 60
  s of tracking - gives its slot to a ranging one found; an unhealthy one
  takes only a free slot. With several
  systems each keeps up to its share - the slots over the systems with a
  satellite tracked (a system searched where none is in view takes none): a
  system under its share takes the slot of one without an ephemeris, else the
  lowest satellite of a system over its share and over 6 satellites; within a
  system a satellite found 3 dB stronger takes the slot of its weakest one
  without an ephemeris (tracked >= 2 s); a satellite with no slot it could get
  isn't searched for tracking - with an array the audit searches it for its
  spatial signature (*Spoofing checks*). A satellite whose clock group (GPS +
  QZSS share one) has fewer than 2 satellites takes no free slot for 20 s
  after a ranging satellite of a group with 2+ was lost: at a recording's loop
  seam / a blockage every satellite is lost at once, and a lone B1C satellite
  (one clock unknown, nothing for the fix) took a QZSS one's slot - the fix was
  gone 4 s at 5 of the clean L1 loop's 6 seams at `cpu` Normal, now at 1; at
  Low QZSS lost its 2 slots for good to a lone Galileo + BeiDou satellite (the
  audit's finds), now kept. A signal that doesn't range (L1S, L1C) gives way to one that
  does, and is searched again first for 4 s once a slot is free (the new one
  may have been a false alarm).
- **Probation**: a satellite found is not a satellite until it proves itself
  - 1 s of phase lock in a row after its first 3 s of cross-correlation
  tests, or its data's time (an SBAS GEO / L1S: a message); one on the
  whole-kHz line of a proven satellite 15 dB stronger of its code family
  proves only by its data. Unproven, it takes a free slot or one that gives
  the fix nothing; a slot a proven satellite holds it may take only once it
  is proven itself, and waits meanwhile in one of 2 probation slots (beside
  the others) - then it takes the slot the rules give it with its tracked
  C/N0, from a proven satellite (one not proven yet is waited for). Not
  proven in 8 s it leaves a probation slot. One in a slot nobody else
  wanted stays: the loss tests decide, as for any channel, but any later
  find takes that slot first ("dropped: its slot goes to G10 (not proven in
  8 s)"). Releasing it there under 32 dB-Hz (33256406) cost the weak-GPS sky
  with a +3 ppm oscillator its G05: 29-31 dB-Hz, no phase lock for 8 s,
  frame sync later; first fix 70 s instead of 52 s. (Its truth: a false
  lock 50 Hz off - PLI 0.26-0.62 just over half its lock level, so the
  false-lock watchdog waited until 44 s; the watchdog now also counts a
  lock that never held 1 s: moved at 24 s, first fix 52 s.) An unproven one lost
  is not searched again as a lost satellite and keeps nobody's slot. The
  roof: a false J08 (36 dB-Hz at the search, a cross-correlation of J02's
  L1S) took the slot of G07, in the fix, and was gone 0.6 s later; false
  G06 / G12 / S120 held free slots 8-18 s at 26-28 dB-Hz.
  `GNSS_PROBATION=0`: none (every find proven at once, as before).
- **Re-take**: a ranging satellite the receiver let go is searched for again
  before anything else, for 60 s. That covers three cases: lost (a gap, a
  blockage), released by the CPU governor (held for as long as the governor
  trims, its 60 s counted from then), or dropped by a slot rule. Each search
  is narrow and deep: around the Doppler its orbit predicts (else where it
  was, moved by the oscillator's change), +-400 Hz plus 4 Hz a second, 4 ms
  coherent under 36 dB-Hz. It runs every second for 15 s, then every 3 s,
  and only into a free slot: it takes nobody's. The fix's satellites go
  first by their worth to the HDOP, then the strongest. One a slot rule
  dropped comes after the lost ones (the rule judged it). Its list's passes
  wait for it. It replaces the lost satellites' 10 ms +-1 kHz search of 4 s
  (still used for second signals and SBAS). The roof's G16, lost in a gap
  train, was taken at -3435 Hz by that search (it was at -3800), lost, and
  not searched again for 70 s; now it is back 0.5 s after the loss, and in
  the fix 15 s after the train once its time (a sub-frame) is read.
  `GNSS_RETAKE=0`: off.
- **Pull-in**: the FLL compares 5 ms prompt sums for a satellite found under
  37 dB-Hz (1 ms products left ~20-30 Hz rms of frequency noise at 34 dB-Hz),
  1 ms above; while tracking the FLL assist uses 10 ms sums kept to the bit
  edges (1 ms ones left ~7 Hz rms: the PLL never locked under ~35 dB-Hz). The
  carrier is refined from the ring before the pull-in where the search's bins
  are wider than the pull-in's FLL holds (a 4 / 10 ms band-limited code, a
  1 ms code with short symbols, NavIC's coarse finds - and GPS / QZSS C/A's,
  with GPS alone too).
- **Bit sync** by energy: of the 20 possible bit phases the one whose 20 ms
  windows hold no bit edge sums the most (tried every 200 ms over up to 3 s of
  the prompts since the phase lock, the same phase three times). Counting 1
  ms sign changes - the usual way - fails under ~38 dB-Hz.
- **Gaps in the input** (the host dropped samples: the plugin fell more than
  the pipe's 1 s behind - a starved CPU). kraken_doa tells the plugin how many
  (SDK *Gaps in the stream*); the receiver's clock runs on over them and every
  channel coasts through - code by its rate, carrier by its frequency, the
  symbol clock by its epochs, whole epochs at once - instead of splicing the two
  sides together (that cost every channel its lock at once: the Pi 5's live
  run lost 24-66 satellites at each of its drops). Measured on the roof's 200 s
  capture with the offline host's `--gaps` (cuts at 40 / 65 / 90 / 115 / 170 s,
  0.05 / 0.5 / 2 / 5 / 0.2 s long), seconds until each satellite of the fix is
  in it again: before, the 2 s cut cost every one 10 s and the 5 s cut 12-13
  s, two satellites didn't come back; now every one is back, after the 0.05 /
  0.2 / 0.5 s cuts all within 1 s, after the 2 s cut 8 of 10 at once (G02 2 s,
  G16 16 s), after the 5 s cut 7 of 11 at once and 4 GPS satellites after 12
  s (their subframes found again). Cut
  5-50 ms at 5 a second for 30 s: the fix in 21 of 26 s, 5.0 satellites (10 of
  26, 2.3 before); at 20 a second for 60 s (21 s of 60 cut): 17 of 38 s (0
  before). Calibration bursts (heimdall's noise source, ~1.05 s every 301 s
  in coherent mode): a span the host flags (`Host::calibrating()`, wire CAL)
  is coasted exactly as a told gap - loops frozen, NCOs running, no lock or
  C/N0 verdict, the navigation decoders told of erasures (`bad_`, epoch()).
  The flag trails the samples at the burst's end (heimdall flags a set when
  it sends it: the sets still in its pipeline go out unflagged, 0-1 packets
  of 6.8 ms on an idle rig, up to ~16 on a loaded Pi): after a flagged span
  the burst lasts while the block's power stays 10 dB over the band's learnt
  power - at least 14 ms, never over 300 ms past the flag (a jammer that
  starts inside a burst goes to the normal paths) - for the receiver, the
  monitor and the checks alike; the debug log says how long it held.
  A coast runs the code at the carrier's rate times the receiver's learnt
  code-rate bias (heimdall's lag servo moves the sample clock apart from
  the LO by ~0.3 ppm; without it every channel came out of a burst ~0.7
  samples late, of a 5 s told gap ~4, and lost lock after 5-60 s gaps - now
  the fix holds through them); what is left - against each channel's own
  steady tracking error before the burst - is measured in the first epochs
  after a burst on every strong channel at once and all are moved by the
  median ("the input's timing stepped -0.24 samples across the calibration
  burst"), so no channel comes out late or on a BOC side peak's flank.
  The key-window tap capture (bursts at 162.4 / 463.5 s found by their power
  step; the offline host's `--cal 162.40:163.50,463.45:464.55`): flagged, E21
  (35-38 dB-Hz) keeps its lock through both - one half-cycle slip after the
  first -, no row lost, the fix 13 throughout; unflagged (as on a tap
  capture), E21 / E26 / E27 / E15 lose their secondary code at each burst,
  E21 is reacquired at 164 s, E15's row goes lost, the fix 13 -> 11. A
  coasted epoch's code runs on the carrier alone (its Doppler times the chip
  rate over the carrier): the DLL's last correction carried over a 1 s burst
  was a range error - on that capture each satellite's pseudorange residual
  against its own mean of the 10 s before, in the first second after the
  burst: up to 66 m, median 21 m (G17 -66 m, G14 +47 m; the gate saw "RAIM:
  G06 (-98 m)"); now up to 4.5 m, median 1.9 m, noise level from the first
  fix after it, all four bursts of the 1100 s capture under 11 m with no
  RAIM or spoofing finding - so nothing keeps a coasted satellite out of the
  fix. For 3 s after a coast (`Channel::reconverging()`) the loops pulling
  back in earn no loss, no false-lock and no cross-correlation verdict, and
  the C/N0 / lock windows start over: nothing is judged on sums straddling a
  gap (the Pi's train of drops - 3.1 s in 8 s with the decoder overloaded -
  lost 17 satellites and dropped four as "a cross-correlation of E33"; an
  offline train did not reproduce it, the Pi's live test judges this). A gap
  upstream of the host (heimdall's) isn't told: three or more
  satellites lost within one loss window count as one (`gap_within`, the
  monitor's and the spoofing checks' question "was there a gap lately").
- **Doppler bound**: once a fix knows the oscillator's offset, a find whose
  Doppler without it is more than a satellite can show - 5.5 kHz (MEO /
  IGSO: 930 m/s = 4.9 kHz + a vehicle, the estimate, the search's step), 600
  Hz for an SBAS GEO (150 Hz + the same) - is a false one and isn't tracked.
  The roof's G10 at -10060 Hz and S140 at -5047 Hz (4 kHz from every real GEO)
  were such. On the real captures (1481 finds) every find that decoded lay
  within 515 Hz (GEOs) / 4.68 kHz of the oscillator; the 33 beyond the bound
  never decoded.
- **The roof's dead rows** (2026-12-15: G06 "tracking" at 0.1 dB-Hz, G04
  "tracking" at 48.5 dB-Hz with no data, G02 at 6.1, G10 / S140 "pull-in")
  were rows 342-358 s old: their channels had ended (the host dropped 278 M
  samples - every drop cost every channel its lock) and the table kept each
  row's last values for up to 10 minutes. A row now says "lost" and goes 30
  s after its channel ends - and the event log says why it ended (lost,
  released by the CPU governor, its slot given to another, dropped as a
  cross-correlation ...): every end of a channel whose acquisition the log
  announced is an event, a self-tested rule; a channel that tracks but gives the fix nothing
  for 60 s (no data time: the longest time to data measured was 46 s) gives
  its slot to a satellite found. An unhealthy satellite still worth its
  DATA is not one of them: a Galileo satellite sending OSNMA (the DSM-KROOT
  / PKR blocks and TESLA keys are the same on every sender, an unhealthy
  one's too) keeps a data slot beside the `cpu` level's slots - one, two
  while every sender helps (no key / chain yet) - out of no fix satellite's
  slot (the roof's E14, the strongest sender, was dropped 0.23 s after its
  ephemeris said unhealthy, and the KROOT never completed). A satellite that
  came in on a data slot and turns out no sender, not in the fix, is the
  first to go when the slots are over - not a ranging satellite that had its
  slot first (the OSNMA scene's E08 pushed G30 out: the first fix 9
  satellites at HDOP 1.6; now 10 at 1.4, as before the data slots). When
  the data slots shrink (the key chain held: two -> one), a HEALTHY
  satellite in the surplus one stays as a ranging channel and is judged with
  the others - the least valuable ranging channel goes (one not in the fix
  before one in it; of the fix's, the one whose loss costs the HDOP least),
  an OSNMA sender
  only when nothing else is left (the key-window capture released E27 / E26,
  45 dB-Hz senders authenticated 0.3 s before, and never tracked them
  again: 3 satellites authenticated instead of 4). A release names its real
  cause ("the OSNMA key chain is held: one data slot fewer"; "fewer
  channels (cpu option)" only when the option lowered the slots), and a
  satellite trim releases is held for the re-take: tracked again once a
  slot is free for it. A second
  signal (L1C / L1S) past its own slot borrows a free ranging slot only
  while one more stays free: borrowing the last one made a loop - the Pi's
  G11-L1C was acquired and "released: fewer channels" 15 times in 20
  minutes, G06-L1C and G21-L1C likewise; second signals shed again within 4
  minutes of their give-back stay off (retried after 10).
- **CPU governor**: the decoder keeps up with real time on the machine it
  runs on. Its load is the wall time it takes per second of input (0.5 s
  windows, smoothed): its own CPU time while it has the core, more when other
  programs take it (its CPU time alone fell when the Pi was starved - four
  busy loops on its four cores - and saw 56 %). Over 80 % it sheds work one
  step per window: the searches' budget first (x0.6, down to 10 %), then the
  second signals' slots (L1C / L1S); between 80 and 90 % nothing more (a
  little short, the protection checks at their rate); over 90 % one step
  every 2 s: a channel not in the fix (the weakest), the fix's surplus over 8
  satellites, then the protection checks slowed x4 - the second-signal
  checks and the audit of satellites with no slot run on, 4 times less
  often, never stop -, then the searches altogether, then a satellite in the fix -
  the one worth least to the fix per CPU second: what each signal's tracking
  costs is measured as it runs (C/A ~10 ms per second of signal on this
  desktop, Galileo E1 ~25, B1C / L1C ~34), what each satellite is worth is
  the HDOP without it minus the HDOP - a C/A satellite stays before a B1C one
  unless the B1C one holds the geometry up, a system's lone satellite (its
  own clock, nothing else) goes early. Behind real time (the load over 100 %
  or a gap the host told of) it stops the searches and the second signals
  first - over 130 % of real time in the first 0.15 s of a window stops
  them at once, inside the window. Slots go only when that is not enough:
  a whole window measured with them already stopped, the backlog still
  growing (measured, not predicted) and the input at risk (past 0.25 s and
  heading over the buffers within a second, or the pipe overflowing twice
  in 4 s). A spike - a page client connecting, a new L1C PRN's first search
  - costs the searches and the second signals alone, and never a slot while
  the decoder's need is under real time and its backlog drains (the Pi,
  settled and with no load, on ab183212: one L1C spike read as a shortfall
  released 7 of the fix's 13 satellites every 40-80 s), nor within 5 s
  after a flagged calibration burst, while every channel re-converges at
  once (only input lost costs slots then). A cut is sized by
  what is still missing, measured: the decoder worked off 1 - g input
  seconds per second (g the backlog's growth, or the told gaps' loss), and
  the cut leaves 85 % of what it kept up with - one cut every 2 s at most,
  each measured anew, so it converges on what the machine gives (ab183212
  went to 5 slots as its first reaction at "CPU 73 %"; with 5 slots one loss
  of lock is no fix). Channels go in the order above, the second signals
  first, never under 5 slots and never a satellite the fix can't do without
  (3 + a clock per system must stay; one alone in its system takes its clock
  with it) - the floor is the last resort.
  Under four busy loops on the test Pi's four cores (74-79 C, 98dcad69 with
  heimdall's set count, 2 x 180 s) the floor is what fits: the cut reached
  5 slots within 3-5 s ("CPU 91 %: searches 0 %, no L1C / L1S", then
  "CPU 114 %: ... 5 slots"; 6 in-fix satellites released at +0.01..+0.11
  HDOP each), every frame had a fix (5-6 satellites at the fewest; 178 /
  139 s without one on ab183212), all 24-25 gaps were told and the fix
  carried through them, and the pre-load receiver was back 19-28 s after
  the load. At the floor the spoofing checks' x1/4 step may toggle (5 cut /
  give-back pairs in one run): left as is - holding them slowed longer
  would trade protection for a quieter log.
  At a mass loss (3+ satellites lost within 2 s) the debug log says whether
  the input was cut upstream: every satellite found again within 5 s, its
  code phase against its lost channel's, and one cut of N samples that fits
  them modulo their code periods ("an input cut upstream (untold)") or none
  ("the channels themselves"). A heimdall without the set count in its
  header drops whole 16384-sample sets unsaid when its conversion worker
  falls 16 sets behind (every core busy): N = 16384 x k.
  Second signals shed again right after coming back are kept off; the CPU
  row says so as the machine's state ("off: this machine can't hold them",
  tried again every 10 minutes).
  After such a cut the receiver comes back ONE step at a time, each held 3
  s and given only where its measured cost fits under 75 %: the searches at
  25 %, then the slots (one, or a few with room for twice their cost), the
  checks, the searches on, the second signals. While the CPUs never idle
  (other work fills every gap the decoder leaves - busy loops, a throttled
  Pi) a step's cost is reckoned at the CPU share the decoder had in the
  overload, not at the low load a few channels show right after the cut. A
  step that overflows within 30 s backs the next one off: 10, 20, 40 s ... up
  to 5 minutes, so a lasting overload settles instead of cycling - and no
  wait once the CPUs idle again (the other work has gone). Otherwise,
  under 65 % with no gap for 10 s it gives back in the opposite order every 2 s - as
  many slots as fit, each with the dearest signal's cost, 5 % under the 80 %
  (no slot filled only to be shed again), the searches at 40 % at least
  meanwhile to fill them. With the backlog at its least and not growing it
  re-probes every 10 s - one step back (the checks, the searches x1.5, the
  second signals) - and sheds again only once the backlog grows: a level
  learnt in one bad second doesn't govern the next minute (the QZSS sky on a
  loaded desktop held its searches at 30 % for 79 s). A new optional channel
  - a second signal, or a ranging one beside 8 in the fix - starts only if
  its measured cost, the first second's pull-in included, fits under 80 %
  (none while the backlog grows); one kept out a minute is said once ("GPS
  L1C: not tracked - no CPU room at this cpu setting"). The event log says
  when it starts and ends ("CPU: the decoder needs 92 % of real time - it
  sheds work to keep up") and every channel it releases, with its reason; the
  debug log each change of stage; `GNSS_TRACE` the load. The CPU row says
  where it stands: "about 90 % of real time; searches for new satellites at
  50 %; 9 of 12 slots" - in 10 % steps, a step moved only 8 points past it,
  and the text changed only when the new one has held 5 s (the Pi's row
  changed 371 times in 20 minutes). The governor works only where the input
  comes in real time (live, kraken_doa's debug playback, the offline host's
  `--realtime` / `--cpu-pace`); a file read as fast as the decoder takes it
  is decoded in full and its CPU row stays empty, so an offline result does
  not depend on what else the machine runs.
  A spike is not a starvation: a page client connecting preempts the
  decoder for a second or two, which the pipe's 1 s absorbs. The decoder
  knows its backlog - the wall time since it started minus its position in
  the input, over its least - and where it heads: its CPU per second of
  input over the share of the CPU it gets, smoothed per window (a stall
  closes one window, four busy loops close every one). Slots go only when
  the backlog plus 1 s of that slope would pass 0.8 s - the buffers' fill
  before they overflow - or the host told of a gap twice within 4 s; a
  spike whose backlog drains costs no slot, only what costs no fix
  (searches, second-signal slots, the checks slowed). `GNSS_GOV_BUF_S` /
  `GNSS_GOV_HORIZON_S` override the 0.8 s / 1 s for a field test.
  **Protection is slowed, never switched off, and the Spoofing check row
  says so** while it applies: "no signs of spoofing (reduced: the CPU can't
  keep up - second-signal checks every 10 s instead of 2.5, satellites
  without a slot checked every 8 s instead of 2)" - only while a check runs
  slower; the searches' share and the slots are the CPU row's. The order: the
  searches, the second signals' slots and the fix's surplus satellites,
  then the checks by rate and the strongest satellites of a system with
  none in the fix (its only view: a spoofer shows there), the fix's own 5
  last; between 65 and 80 % the searches take the room left in proportion
  to their own load. Before the first fix the second-signal checks and the
  audit run from 8 s after the start (at half rate when the searches are
  cut): a takeover before the first fix is when they matter, and the first
  8 s are the passes' alone - a search between them moves theirs to other
  samples (the roof's 45 s capture "acquired" three GPS PRNs at another
  satellite's Doppler and fixed 8 satellites instead of 10). The Jamming row's monitor is never
  shed. Catalogue spoofers on a machine 1 / 1.5 / 2 / 3 times slower
  (`GNSS_CPU_SCALE`, `GNSS_GOV_CLOCK=cpu`, streamed), seconds to SPOOFING
  LIKELY:

  | scene | 1x | 1.5x | 2x | 3x |
  |---|---|---|---|---|
  | gnss-sbas-geo-spoofer | 31 | 31 | 64 | 61 |
  | gnss-gal-spoofer | 20 | 24 | 34 | 61 |
  | gnss-b1c-spoofer | 28 | 42 | 74 | not in 90 s |

  (before the protection floor: 31 / - / none / none, 24 / - / 75 / none,
  43 / - / none / none). The limit is the CPU: at 3x the B1C scene's 6 GPS
  channels and the monitor take ~55 % of the load, its B1C searches get
  4-11 % of their budget and find the spoofed satellites ~20 times slower -
  the CPU row says "searches for new satellites at 5 %" meanwhile. The note appears once a
  reduction has held 5 s (a cold start's first windows over 80 % are no
  "can't keep up") and goes with it; the checks are given back first when
  the load falls, with no learnt ceiling (the Pi's row still said "reduced"
  two minutes after a starvation). A second signal is not searched while the
  governor sheds them, and given back only with room for its own measured
  cost (L1C ~75 ms per s on the Pi: G11-L1C was acquired and shed 11 times
  in one starvation run).
- **Near-misses**: a pass's search under the threshold whose peak still
  stands out (metric >= 0.85 x the threshold and >= 1.2 x the next peak) is
  run again on later samples within 1.5 s, the same search. A block whose
  start puts a secondary-code or data sign change inside the coherent sum
  halves the peak: the Galileo spoofer scene's E07 (41-43 dB-Hz) missed at
  10.38 s (0.94 x the threshold) and was next searched 47 s later, after the
  takeover - now found at 11.85 s, the three one-system takeover scenes
  LIKELY at 64 / 64 / 59 s again. Empty PRNs: 1-4 % of their misses qualify
  (the roof's 45 s capture and three generated skies). Under 35 % (a machine plainly free
  again) it gives back 3 s after the last gap, not 10, with the searches at
  once at Normal's whole budget. It learns what the machine carries: a slot
  shed within 4 minutes of a give-back (and of the shed before), on its own
  CPU and not a neighbour's, stops later give-backs of what that give-back
  gave - slots at the level that last held a minute, the searches' share,
  the audit or the second signals - retried one step every 10 minutes, all
  at once when each signal's measured cost falls to 70 % of what it was.
  High sheds its searches only down to Normal's budget, then the second
  signals and the audit, then the searches on (its 10 % floor is Normal's
  work, not 10 % of its 5000 FFT/s); while anything is shed no satellite in
  the fix gives its slot to a newcomer (G08 went for C23 and the governor
  released C23 0.1 s later). After a band / window change or a reset the
  searches' cold-start 6x is only what the machine is known to carry: the
  tracking's load and the searches' measured CPU per FFT leave room for (a
  new process starts at 6x: nothing is known yet).
  Input that isn't real time (an offline file read as fast as the decoder
  takes it: `Host::realtime()` false) isn't governed - the catalogue and
  regression runs stay deterministic however busy the machine is. A search
  runs whole in one step: a new L1C / B1C PRN's ~350 ms (search + Bluestein
  replicas) is one step's on the sample path, on a Pi some tens of packets
  dropped and told as a gap (slicing it was tried and taken out:
  docs/dev/plugin-gnss.md).
  `GNSS_GOVERNOR=0` turns it off; `GNSS_CPU_SCALE=X`
  multiplies the load (a slower machine on a fast one - with the offline
  host's `--cpu-pace X` and `GNSS_GOV_CLOCK=cpu`: the thread's CPU time, not
  the wall, on a busy host).

### False locks (one watchdog for every signal)

A channel can hold C/N0 while its carrier sits an alias of the loop's sums
off (1 / 2T: 50 Hz for 10 ms sums, 100 Hz for the pull-in's 5 ms). One
watchdog (`Receiver::false_lock`, from housekeeping) looks for the sign the
signal itself gives:

- a pilot with a secondary code (B1C, L1C, NavIC L1): no phase of the code
  fits the prompts' signs at >= 28 dB-Hz - the Costas loop's other stable
  point (B1C: 7 % of its acquisitions held 50 Hz off for good before);
- a data-only signal flagged `SigDef::pull_refine` (NavIC L5 / L1), and GPS /
  QZSS C/A (`Receiver::pull_refine`): C/N0 >= 28 dB-Hz but no phase lock - the
  PLI under half its lock level, or a lock that never held 1 s (NavIC L5 sat
  50-130 Hz off, kicked by DME pulses; QZSS J07 at 43 dB-Hz 53 Hz off its own
  L1S in Tokyo).

For 3 s (then every 2 s while it stays) the carrier is refined from the ring
and moved by the offset when that is more than 0.6 of the alias (30 Hz for
both loops) and within what the estimate holds (0.75 / T, 0.95 / T with a
secondary code): the NCO and the loop's integrator moved, the FLL's sums and
the secondary-code test started over. A third sign: an SBAS GEO (or a QZSS
L1S channel) under 32 dB-Hz that decoded no message in 30 s (a GPS
satellite's cross-correlation) is dropped and searched again a minute later.
GPS / QZSS C/A get both, beside other systems (6 C/A channels in 16
multi-system runs held 50 Hz off for good before, none after; in 26 weak
one-antenna GPS skies at 47 N the default settings fixed 26 instead of 22,
median 46 s instead of 61) and - since 2026-10-23 - with GPS + SBAS alone
too, where the GPS receiver had neither.

**A cross-correlation after a move, and by its data** (the adversarial
verification, Auckland, G05 at 57 dB-Hz, no QZSS in the sky): QZSS J01 was
found 80 Hz off G05's line (the acquisition's 40 Hz guard missed it), the
watchdog moved its carrier onto G05's (+995 / +994 Hz) at 3 and 9 s - past the
cross-correlation check, which looked at a channel's first 3 s only - and J01
decoded G05's subframes as its own: an ephemeris of sqrt A 5172.9 (a GPS
orbit), RAIM -18 km, "QZSS time -98 us off GPS", SPOOFING LIKELY at 69 s.
Now every move starts the channel's 3 s again (`Channel::xc_from_ms`: J01
dropped 0.5 s after the second move, "a cross-correlation of G05"), and two
backstops follow the data: a channel whose clock / orbit subframe (1-3,
words 3-10) is bit for bit another satellite's of the same TOW is the
other's cross-correlation when 18 dB weaker (`NavDec::dup_key`; with the
moves' window off: J01 dropped at 56 s "(its data, 24 dB weaker)"); an LNAV
orbit that isn't its system's (sqrt A outside 5100-5210 for GPS, 6400-6600
for QZSS - the MEO's 5153.6, the QZO / GEO's 6493.4) isn't stored and its
channel is dropped (`NavDec::foreign_orbit`; with both off: at 68 s). The
strong-satellite scenes (Auckland and Tokyo, one satellite of every system
at 52-57 dB-Hz): "suspicious" at most (3 satellites over 53 dB-Hz, the weak
in-band signal) at every `cpu`.

**GPS alone: the pull-in refine** (the GPS regression with every other
system off, before / after; FL = channels left at >= 33 dB-Hz without a
phase lock at the scene's end):

| Scene | Before | After |
|---|---|---|
| CW jammer (10 s) | G25 held 95 Hz off (phase lock -0.19), no bit sync | G25 locked (0.98), bit sync |
| Chirp jammer (10 s) | G25 95 Hz off (-0.05) | G25 locked (0.98), bit sync |
| Loop (56 s, the sky twice) | G25 false-locked after the seam, 9 in the fix | 10 in the fix, HDOP 0.7 (0.8) |
| gps-sdr-sim Tokyo (45 s) | G12 50 Hz off for 43 s (-0.33), no subframe | G12 locked: frame sync, 4 subframes (one watchdog move) |
| Sky, spoofer, noise, pulse | - | the same results; C/N0 / Doppler / residual readings 0.1 apart |
| Placed, quiet, weak, weak1 | - | identical |

The regression's new baseline is that run (`.tmp\reg_base_final`).

## GLONASS L1OF

GLONASS sends every satellite on its own frequency, 1602 MHz + k x 562.5
kHz (k = -7..+7), all with the same 511-chip code (0.511 Mchip/s, 1 ms).
The VFO's 2.4 MHz hold 4 channels (carriers +-281.25 / +-843.75 kHz from
the centre, <= 0.33 dB of each one's main lobe lost):

| `glo_window` | centre | channels |
|---|---|---|
| auto (= band G1) | 1601.71875 MHz | k -2..+1 |
| 1 | 1598.90625 MHz | k -7..-4 |
| 2 | 1601.15625 MHz | k -3..0 |
| 3 | 1603.40625 MHz | k +1..+4 |
| 4 | 1605.09375 MHz | k +4..+7 |

Four windows cover every channel. On band G1 a window other than the VFO's
is tuned to once, like the band option; band auto stays on the window the
VFO is on (2026-12-18: the page shows `glo_window` only while Band is G1, so
it no longer steers band auto unseen). Antipodal satellites share a k (never both in view from one place),
so a channel is a satellite. How many are in one window (BRD400DLR, 2026-10-20,
Auckland, healthy, above 10°): mostly 2-3, 4 for about an hour at a time a few
times a day (k -2..+1: 13:40-15:30 UTC; k -3..0: 00:10-01:00 and 22:20-23:30;
k +1..+4: 04:20-05:00 and 18:40-19:20) - a GLONASS-only fix is the exception,
GLONASS's bearings, jamming / spoofing checks and time are not. An automatic
window choice from the almanac is not done (a retune resets the receiver,
almanac included).

- Acquisition: one search per channel (the code is the same for all); the
  channel's satellite is `Rk+n` until string 4 names its slot n, then `Rnn`
  (its talker, table row and spoofing entry follow; a re-acquisition on that
  k starts with the slot it had). A channel a deep or aided search missed is
  searched again after 5 s (GPS: 20 s - a window has only 4 channels; a
  satellite blocked for a few seconds came back up to 20 s late)
- Navigation (`nav_glo.cpp`): the 10 ms meander found by energy, the time
  mark (30 chips at the end of each 2 s string) by correlation and confirmed
  by the next one, the relative code undone, the 85-bit strings Hamming-
  checked (single errors corrected, doubles rejected); strings 1-4 of one tb
  = the ephemeris (PZ-90.11 state vector, clock tau / gamma / dtau), string
  5 = date (N4 / NT) / tau_c / tau_GPS, strings 6-15 = the almanac (5
  satellites per frame, each with its k); transmit time = the string's time
  mark + the code phase
- Time of day: string 1's t_k (hours 0-23, minutes 0-59 - out of range = no
  time). A string 1 that disagrees with the time kept moves it only when the
  next string 1 (30 s on) or the other GLONASS satellites' time says the same
  (one miscorrected string would move it by minutes or hours). A satellite
  without a time yet - found again after a blockage, rising - takes it from
  another GLONASS satellite whose own string 1 gave it (the strings of every
  satellite start within ~25 ms of each other: one time scale, 19100 km
  orbits): its string m is put on the even second nearest the other's time
  if string m starts there; its own string 1 confirms it (a mismatch is a
  "transmit time jumped" note). Only from a string decoded within the last
  3 s, so a jump of the whole signal (a recording's loop seam) lends nothing
- Orbit: 4th-order Runge-Kutta of the ICD's PZ-90.11 equations (with the
  luni-solar accelerations of the ephemeris) from tb; the ephemeris is used
  within its tb interval (+-15 / 30 min by P1)
- No ionosphere model is broadcast: a GLONASS-only fix's height carries the
  ionosphere (tens of m by day). GLONASS and GPS can't be in one tuning (22.6
  MHz apart), so no inter-system fix either
- Inter-channel code bias: each FDMA channel's code delay through the
  KrakenSDR's tuner differs - on the roof Pi k +1 ~45-65 m above k 0, k -1
  and k -2 ~10-45 m below it, on two days -, not corrected. With 4
  satellites in a 2.4 MHz window the geometry is often poor (HDOP 18-45 on the
  Pi), and the fix lands hundreds of metres to km away with residuals of 0.0 m
  (no redundancy). The spoofing position check allows for it (*Spoofing*:
  position)
- Time: GLONASS = UTC(SU) + 3 h; GPS time from it with the leap seconds
  (assumed 18 s when no UTC message was decoded: "leap seconds assumed")
- Second-signal search (FDMA): every other search covers the channel's whole
  Doppler range (+-5 kHz around its carrier with the clock known): two
  signals on one k at any Doppler can't both be genuine - antipodal
  satellites are never in view together ("one k from two directions")

## BeiDou B1I (band `B1I`, 1561.098 MHz)

The B1I open signal of every BeiDou satellite (BDS-SIS-ICD-B1I-3.0): a
2046-chip truncated Gold code at 2.046 Mchip/s (BPSK(2), one code period =
1 ms = 2400 samples), PRN 1-63. It has its own band: the VFO sits on
1561.098 MHz (`band` = B1I - the plugin asks the host to tune there; `auto`
picks it when the VFO already is). B1I shares no band with GPS L1, so a VFO
receives either GPS + SBAS (+ the L1 systems) or BeiDou B1I, not both; the
`bds` option (on / off) switches the system (B1C too).

- **Two messages.** MEO and IGSO satellites send D1 (50 bit/s) under the
  20-chip NH code (1 kbit/s): the receiver finds the NH code's phase from
  the prompts' signs, wipes it and hands the decoder 20 ms bits. The GEOs
  (C01-C05, C59-C63) send D2 at 500 bit/s (2 ms bits, no NH code; the bit
  phase is found by energy). Both: 300-bit subframes, preamble 11100010010,
  BCH(15,11) with words 2-10 interleaved - decoded by maximum likelihood
  over all 2048 codewords of each word (a word with one wrong bit and many
  with two are corrected; the preamble's complement = inverted polarity).
- **D1** (6 s subframes, SOW a multiple of 6): subframes 1-3 = clock,
  TGD1 / TGD2, the BDS ionosphere coefficients, ephemeris; subframes 4-5 =
  the almanac pages (SV 1-30, and SV 31-63 time-shared when AmEpID = 11),
  health, BDT - GPS / Galileo / GLONASS and BDT - UTC. A D1 ephemeris takes
  18 s from a subframe 1 (~20-32 s after the start).
- **D2** (0.6 s subframes; all five of a 3 s frame carry the frame's SOW,
  subframe j starts SOW + 0.6 (j - 1) - confirmed on the real recording, see
  Tests): subframe 1 pages 1-10 hold the GEO's ephemeris in pieces - 30 s
  for all ten (~30-42 s after the start). Only words 1-5 of a page carry
  data (bits 151-300 are reserved, ICD 5.3.3.1): a page is judged - its
  corrections, its two-copy check - on those, so bit errors in the reserved
  half don't throw it away (a weak GEO's ephemeris 1-2 dB earlier).
  Subframe 5: the almanac, health and time pages (ICD 5.3). The GEO orbit is
  the ICD's own form (the -5 deg rotation, Table 5-11).
- **Time** BDT = GPST - 14 s (BDT week 0 = GPS week 1356). The single-
  frequency user's group delay TGD1 is applied. BDT - UTC (D1 SF5 page 10 /
  D2 page 102) gives the leap seconds: the "GPS time" fact uses them (no
  "leap seconds assumed" once the page came). The ionosphere: BeiDou's own
  model (5.2.4.7 - not GPS's Klobuchar: geographic latitude of the pierce
  point, a full cosine, a 375 km shell), applied to every B1I measurement
  (`nav_d1d2_corr.cpp`) - before the first fix at the station's location,
  so the first fix has it too.
- **DoA per satellite by code**, as for GPS: each satellite's prompt on
  every antenna -> its steering vector -> a talker `C19` (MEO), `C08` (IGSO)
  or `C01` (GEO - a fixed point in the sky, so its bearing is a steady
  reference: the 📡 DF panel's Δ pos against its sub-satellite point).
- **Acquisition.** Blind: 1 ms coherent (the NH chips / D2 bits flip every
  1-2 ms), up to 80 x 1 ms non-coherent. Aided - once the receiver has its
  own fix and the satellite's orbit (its ephemeris, or an almanac from any
  B1I satellite's pages): the satellite's time at the receiver is known to
  microseconds, so the block is aligned to its code epochs and data bits
  and the NH code wiped - 8 x 10 ms coherent, as GPS's deep search (D1
  satellites ~5 dB weaker found; the GEOs keep the 1 ms search).
- **More satellites than slots** (15-20 B1I satellites in view in Asia, 12
  slots at `cpu` = 1): a satellite found 3 dB stronger than the weakest one
  without an ephemeris (tracked >= 2 s) takes its slot - the 12 strongest
  are kept, not the 12 lowest PRNs. `cpu` = 2 (16 slots) tracks more at
  ~1.3x the CPU.
- **Replica band +-1.04 MHz** (the 2.4 MHz keeps +-1.2): the monitor
  notches lines in the inner 7/8 of the band only, and a CW between that and
  the edge made false "two signals of one PRN" (SPOOFING LIKELY) on a real
  recording (Tests). Costs 0.28 dB with a flat band; on the real recording
  the satellites' C/N0 changed by -0.1 .. +2.6 dB (the band's edge there
  held more noise and spur than signal).
- **Spoofing checks** as for GPS. The "two signals of one PRN" check allows
  for B1I's stronger cross-correlation: the strong satellites' predicted
  leaks are summed and include the partial correlations the D2 / NH sign
  flips cause; a Doppler row lifted as a whole (a CW switched on, not
  notched yet) is no second signal.
- Facts and table: as for GPS, plus per satellite the message (D1 / D2), the
  BDT week / SOW, the BCH corrections per subframe, the D2 ephemeris pages
  received (n of 10); events: ephemeris decoded (AODE, toe, BDT week),
  BDT - GPST (A0GPS), BDT - UTC with the leap-second fields.

## BeiDou B1C (L1 band, 1575.42 MHz)

BeiDou-3's open signal on L1 (BDS-SIS-ICD-B1C-1.0, CSNO 2017), sent by the
MEO and IGSO satellites (the ICD: not by the GEOs). Option `bds` (on by
default; it also switches B1I on its own band). In the table, on the map and as
talkers the satellites are `C07`, `C19` ...

- **Signal**: data (B-CNAV1, 100 symbols / s) as BOC(1,1) on I, the pilot's
  BOC(1,1) part on +Q with its 1800-chip secondary code (one chip per 10 ms
  code period = 18 s) - what a 2.4 MHz receiver sees of QMBOC(6,1,4/33); the
  BOC(6,1) part lies outside the band. Codes: 10230-chip truncated Weil codes,
  PRN 1-63 (`codes_bds.cpp`, all 378 ICD check values). Every PRN is searched -
  the BDS PRNs were re-assigned in April 2026 (BDS-3 IGSO now C06-C08, MEO
  C11-C14, C19-C42 ...), so no list of today's transmitters is built in.
- **Receiver**: band-limited replicas, the loops on the pilot (73 % of the
  in-band power), the secondary code synchronised from the prompts' signs
  (~4-5 s after the acquisition) and wiped, the data demodulated against it. The
  C/N0 shown is data + pilot inside the 2.4 MHz. The search uses the pilot alone
  (half the FFTs of a data + pilot search for ~1 dB); a search aimed by an orbit
  (almanac / ephemeris) integrates 16 x 10 ms. A pilot channel whose secondary
  code doesn't sync at >= 28 dB-Hz is moved off its false lock 1 / 2T (50 Hz)
  away (*False locks*).
- **B-CNAV1** (`nav_bcnav1.cpp`): frame sync on subframe 1 (this satellite's
  PRN word BCH(21,6) + the SOH word BCH(51,8), both polarities), the frame
  (1800 symbols, 18 s) through the 36 x 48 de-interleaver, the GF(64) LDPC
  codes of subframes 2 / 3 and CRC-24Q (`ldpc.hpp`; decoded a few LDPC
  iterations per 10 ms step, one satellite's frame at a time, so a frame
  that won't decode never stalls the receiver); time = BDT WN / HOW
  (subframe 2) + SOH x 18 s, BDT = GPS time - 14 s (BDT week 0 = GPS week
  1356); subframe 2 (every frame) = the whole ephemeris (CNAV-type: A_ref + dA,
  A-dot, dn0, dn0-dot ...), clock and group delays (the pilot's TGD_B1Cp is
  applied - eq. 7-4; ISC_B1Cd shown); subframe 3 pages: BDGIM (the ionosphere,
  below), BDT - UTC (leap seconds), BGTO (BDT - GPS / Galileo / GLONASS), the
  reduced and midi almanacs (they aim the search for the other B1C
  satellites), health. IODE must be the 8 LSBs of IODC (else the previous
  ephemeris is kept); an ephemeris that changes without a new IODE counts for
  the spoofing check. A frame whose subframe 1 was lost (a calibration burst, a
  fade) is decoded with the previous frame's polarity.
- **Health**: HS != 0, SIF = 1 (signal abnormal) or DIF = 1 (message error over
  its predicted accuracy - ICD Table 7-23) leave the satellite out of the fix
  ("UNHEALTHY" in the table, the flags in its details); AIF (SISMAI valid or
  not) is shown only.
- **Ionosphere (BDGIM)**: page 1's nine coefficients on the ICD's predicted
  background (17 terms of Table 7-12, 12 periods from 8 hours to 11 years)
  (`bdgim.cpp`, checked against an independent evaluation to 1e-9 m). While
  GPS's Klobuchar parameters are not known yet (GPS's page 18 comes once in
  12.5 min, BDGIM every ~72 s) every satellite of the fix - BeiDou and the
  others - gets BDGIM's delay at its carrier; once Klobuchar is known it stays
  the fix's one model. A BeiDou-only fix (B1C alone, 120 s scene): height +4 m
  without it, -1 m with it.
- **Time to first fix**: a frame starts every 18 s (BDT = 0 mod 18 s), so the
  first ephemeris comes 18-36 s after a satellite is tracked. With GPS in the
  sky BeiDou joins the GPS fix with a receiver clock of its own (the
  inter-system bias is shown with the receiver clock: "BeiDou - GPS time +x
  ns");
  alone it needs 4 satellites (and their geometry: 4 on a cone gave PDOP 78 -
  no fix until a 5th).
- **Channels**: 8 GPS + 9 B1C in view at `cpu` Normal (12): 6 + 6 tracked
  (before the per-system shares: 8 GPS + 4 B1C). The shares go over the
  systems with a satellite tracked: with QZSS and NavIC counted where none
  are in view (47 N 8 E, 8 GPS + 8 B1C) it was 8 + 4 again; now 6 + 6.
- **Details** of a satellite: SOH, orbit (MEO / IGSO), health + integrity
  flags, IODE / IODC, group delays, the data polarity, whether the secondary
  code's epoch was the frame start, LDPC iterations.
- **Spoofing**: every generic check works for the B1C satellites (keyed by
  satellite): one direction for all PRNs (B1C with GPS: a spoofer faking only
  BeiDou is caught by the BeiDou satellites' common signature while GPS stays
  genuine), two signals of one PRN, the fix vs the station, residuals, time
  jumps (SOH / HOW against the running time - only from a clear subframe 1
  with a good subframe 2, so a mis-decoded weak SOH word doesn't read as a
  jump; the text names the system's time: "BeiDou time jumped ..."). "Clear"
  is judged against the frame's typical symbol, and an erased symbol counts
  nothing: on the key-window tap capture a calibration burst nobody had told
  the plugin about erased 57 and 70 of two satellites' 72 subframe-1
  symbols, and the 15 and 2 left decoded to SOH words that "jumped" C29
  -810 s and C30 -1782 s - "⚠ GNSS SPOOFING LIKELY (score 4)" at 1087 s. A
  doubtful step is confirmed only by the next frame that says the same step
  with its own subframe 2 good, and a satellite's first time needs a clear
  SOH. On that capture the 110 clean frames read 0.83-1.00 (0.6 needed),
  the two erased ones 0.18 and 0.03. GPS / QZSS L1C (CNAV-2) and NavIC L1
  read their TOI the same way; an L1C TOI read inverted (a half-cycle slip
  between subframes 1 and 2: that word inverted is another TOI's, 256 off)
  that is the running time's is taken as such,
  ephemeris changed without a new IODE. A fix of several systems leaves out
  the satellites the spatial test found arriving from ONE direction when the
  others still give a fix: a spoofer of BeiDou alone (+6 dB, no genuine B1C)
  put the GPS + BeiDou fix 2.4 km off and 2.3 km under the ground; now the fix
  stays GPS's (event "N satellite(s) arriving from one direction left out of
  the fix"). So does a system two or more of whose satellites show a second
  signal (below, *Two signals of one PRN*). One system alone keeps its
  (spoofed, flagged) fix. B1C's own:
  once the secondary code is synchronised the data's sign is absolute - a
  frame whose data / pilot relation is the wrong way round (two in a row) is
  the hint `b1c_quad` (weight 2). B1C has no navigation-message
  authentication.
- Jamming is band-generic. B1C's BOC(1,1) spectrum has a null at the centre
  and peaks at +-0.76 MHz: a CW on the centre hurts C/A more than B1C, one at
  +-0.76 MHz the other way round.

Measured on the air (Pocket SDR's 30 s L1 recording, 2022-01-14, Japan,
resampled to 2.4 MHz): eight B1C satellites tracked (C20 C23 C25 C32 C37 C38
C39 C41; their Dopplers within 2.6 Hz of the IGS broadcast orbits once the
receiver's -216.5 Hz oscillator offset is taken off - the GPS fix's own: +217
Hz), found 3.8-7.5 s after the start with B1C alone (`cpu` High; 7.3-14.9 s
before the pilot-only search), 8.7-19.7 s beside GPS. The recording's only
complete B-CNAV1 frame starts at 3.19 s - too early for a search of all 63 PRNs;
a test build searching C19-C46 decoded it for C20 / C23 / C25: ephemerides
within 0.05-0.11 m of the IGS broadcast records over +-15 min, clocks within 2
ns, the pilot's secondary code starting with the frame (the ICD doesn't say so;
Pocket SDR assumes it) and the data's sign the ICD's relation (data I, pilot
+Q).

## One satellite, two messages (BeiDou B1I / B1C, NavIC L5 / L1)

BeiDou sends D1 / D2 on B1I and B-CNAV1 on B1C, NavIC its L5 and its L1 SPS
message, under one satellite key. Their elements, issue numbers (AODE, IODE,
IODEC) and group delays (`Eph::tgd` is that signal's) differ, so every
ephemeris carries the message it came from (`Eph::msg`), and one rule
(`navdec.hpp`: `eph_claim`, `eph_last`, `eph_store`) decides which one the fix
and the searches use: **the message of the signal tracked now** - its
pseudoranges are corrected with that message's group delay. The two signals
are never tracked at once (B1I / B1C and L5 / L1 are more than the 2.4 MHz
apart), so the other message's ephemeris is one kept from the other band. A
decoder starting on its key puts back its own message's last ephemeris in
place of the other's (or removes it until its own comes: its channel is
tracked already, the aided search that needed it is done); a decoded one
replaces the other message's; "changed without a new issue of data" compares
like with like (its own message's last one only - another message's of the
same number isn't the same set).

## QZSS (L1C/A, L1C/B, L1S) + L1C (GPS III / QZSS)

Japan's QZSS satellites are geosynchronous: three in quasi-zenith orbits
(QZO, a figure eight over Japan / Australia), the others geostationary (QZS-3
at 127° E, QZS-6) or quasi-geostationary (QZS-7). Seen from Asia-Oceania only
(from New Zealand / Australia low in the north-west). Options `qzss` (its
satellites, L1S and the QZSS L1C) and `l1c` (the L1C signals of GPS III and
QZSS satellites).

- **Ranging signals, one per satellite** (IS-QZSS-PNT-006 Table 3.1.1-1):
  L1C/A (PRN 193-201, GPS's C/A family + LNAV) or **L1C/B** (PRN 203-206, the
  same codes with a BOC(1,1) subcarrier - the satellites of C/A 196 / 197 /
  200 / 201 send one of the two; in 2026 QZS-1R J04 and QZS-6 J08 send L1C/B).
  Keys and talker ids are the satellite's: `J02` = PRN 194, an L1C/B one
  under its C/A number (203 -> `J04`). In the fix with GPS: QZSS time is GPS
  time (one receiver clock, no inter-system bias). 198 / 202 (the
  non-standard codes) are not searched.
- **LNAV** as GPS's (`nav_qzss.cpp` adds the QZSS pages): the ephemeris (sent
  the hour before its toe, IODC with the fit-interval MSBs), the 6 health bits
  (`Eph::health` 0 when the MSB and the bit of the signal tracked are clear -
  the bit of the signal NOT sent is always 1), the **alert flag** (HOW bit 18:
  "don't use" - the satellite leaves the fix, its row reads UNHEALTHY; also in
  the default message, words 3-10 failing parity), almanacs of the other QZS
  (SV ID 1-10: QZO / GEO reference e and i; they aid the searches), SV ID 51
  (almanac health / week), 56 / 61 ionosphere + UTC (leap seconds), 55 text
  messages (in the log), 60 QZNMA (counted, not verified).
- **L1S** (PRN 183-186, 189: the SLAS / DC Report messages on the SBAS
  framing - decoded by the SBAS module, `nav_sbas.cpp`, *SBAS* below):
  searched only beside its satellite's L1C/A or L1C/B (its Doppler),
  `J02-L1S`. A second signal of the satellite - not in the fix; a spoofer has
  to fake it too. MSAS on QZS-3 / QZS-6 (PRN 129 / 137) is the SBAS module's:
  the same satellite then shows twice (as `S129` and `J07`).
- **L1C** (GPS III PRN 1-32 + QZSS 193-201, IS-GPS-800J / PNT-006 3.2.3,
  option `l1c`): searched only beside the satellite's C/A; the pilot (TMBOC:
  its BOC(6,1) chips are masked - ~0.7 % of their power is inside 2.4 MHz)
  with the L1CO overlay (1800 chips = the CNAV-2 frame start), and the data
  channel's **CNAV-2** (`nav_cnav2.cpp`: LDPC + CRC-24Q, both polarities;
  subframe 2 ephemeris / clock, subframe 3 page 1 UTC + ionosphere): a
  `G05-L1C` row. Not in the fix: its orbit is **compared with the C/A's
  LNAV** - more than 100 m apart = "one of the two signals is not the
  satellite's" (a spoofing finding).
- **Acquisition (why QZSS takes little from GPS)**: QZSS has its own
  acquisition list with **a quarter of GPS's budget share**, and a deep search
  that missed is repeated after 60 s, not 20 (the satellites don't rise like
  GPS's): outside Asia-Oceania every QZSS search misses - measured on 12 weak
  one-antenna GPS scenes in Europe, QZSS on: 77 GPS satellites acquired (69
  within 20 s) against 74 (65) with it off. L1C/B is searched **blind only in
  the deep pass** (10 ms coherent, fine frequency bins), or narrow once an
  almanac gives its Doppler: its 1 / 4 ms searches false-locked 50-100 Hz off
  (11 of 48 / 5 of 47 at 36-40 dB-Hz). So an L1C/B satellite comes later -
  ~30 s with an almanac page of another QZS, minutes from a cold start beside
  a full GPS sky. L1S and L1C take channels only when free: a ranging
  satellite takes the slot of one of them. With the default 12 channels a
  full sky over Japan (8+ GPS + 5 QZSS) leaves no slot for them; CPU use High
  (16) does. The Japan sky's QZSS Dopplers are small (Tokyo: within ±700 Hz;
  from Australia / NZ up to ±2.5 kHz, the GEOs < 10 Hz, QZS-7 ~150 Hz) - a
  QZSS Doppler far from its almanac / ephemeris is the spoofing check's.

## SBAS L1 and QZSS L1S messages

- **SBAS satellites** (PRN 120-158: WAAS, EGNOS, MSAS, GAGAN, SDCM, BDSBAS,
  KASS, SouthPAN ...) are tracked and **decoded** (`nav_sbas.cpp`): the 500
  symbol / s stream (two 1 ms epochs a symbol, its phase by energy - and
  watched on: a 1 ms slip of the epochs is found from the other phase's
  energy and followed), the K = 7 rate-1/2 code decoded as a stream, the
  250-bit messages found by their preamble (0x53 / 0x9A / 0xC6 in turn) and
  CRC-24Q, the polarity from the CRC. Each GEO's row (details) lists the
  message types received, Es/N0, test mode (MT0 - "do not use for
  safety-of-life"; MT0 carrying MT2's content = SouthPAN's "MT0/2"), the PRN
  mask (MT1), the fast (MT2-5, MT24) and long-term (MT24 / MT25) corrections,
  the ionosphere grid (MT18 masks, MT26 delays), the GEO's own navigation
  message (MT9: its position, URA - 15 = not for ranging, as SouthPAN), the
  GEO almanacs (MT17: every GEO of the provider, its provider ID, ranging on /
  off), network time / UTC (MT12), the time, its Doppler against its orbit,
  its direction against the array fitted on the GPS satellites, and - with
  the option on - how many GPS satellites its corrections corrected. MT10,
  MT27 and MT28 are counted only.
- **Up to 3 GEOs are tracked beside the CPU option's channels** (8 / 12 /
  16): they don't range and cost little (a 1 ms code), so a GPS sky filling
  every channel no longer keeps them out. A GEO lost (a blockage) is searched
  for around its last Doppler every 5 s for 10 minutes; an SBAS channel under
  32 dB-Hz that decodes no message in 30 s (a strong GPS satellite's
  cross-correlation) is dropped (*False locks*).
- **QZSS L1S** (SLAS + DC report, PRN 183-189 - its codes come with the
  QZSS module): the same framing, the SLAS messages (IS-QZSS-L1S-009):
  monitoring stations (MT47), PRN mask (MT48), IOD (MT49), DGPS corrections
  per station (MT50, shown, not applied - SLAS is for Japan), satellite
  health (MT51), DC reports (MT43 / 44, counted), test mode (MT0).
- **The GEO's position**: MT9 becomes the satellite's ephemeris (an ECEF state
  at t0, dated by GPS time), MT17 its almanac (and its position while it
  sends no MT9 of its own) - so a GEO has a direction in the table, a
  sub-satellite point on the 🗺 Map (the 📡 DF panel compares its bearing
  with it) and takes part in the spoofing checks with a known direction.
- **Time**: the message stream gives its GPS second only mod 3 (the
  preamble); the GPS satellites' LNAV subframes 4 / 5 give the rest (the
  GEO's transit ~0.13 s, a GPS satellite's ~0.08 s), checked against the
  preamble cycle (0x53 on the 6 s GPS epochs) - only a GPS time taken since
  the GEO's channel began (at a looping recording's seam the old one is 120 s
  off), and GPS time going back is followed once the same GPS satellite's
  next subframe confirms it. SBAS satellites stay out of the fix (no GEO
  ranging: SouthPAN's MT9 says URA 15).
- **Corrections in the fix** (option `sbas_corr`, off by default - the
  decoded state shows either way). 1 = the GPS satellites in a GEO's PRN mask
  get its long-term (satellite position + rates, clock) and fast (pseudorange)
  corrections and the grid's ionospheric delay (`sbas_corr.cpp`, DO-229 A.4.4:
  the IODE of the ephemeris used must match, UDREI <= 13, the ICAO time-outs -
  fast 18 s, long-term 360 s, mask 600 s, grid 600 s; the pierce point at 350
  km, 5 deg cells, three corners when one is missing). 2 = also from a GEO in
  test mode (MT0): SouthPAN broadcasts only MT0/2 in its early open service -
  its corrections are meant for positioning, not for safety-of-life use. The
  GEO's row says what was applied (fast + long-term to N GPS satellites, the
  grid to M) or why nothing was.

## NavIC (India's IRNSS): L5 SPS and NVS-01's L1 SPS

Option `irn` (NavIC satellites, on by default; `irn=0` leaves both signals out).

**L5 SPS (band `L5`, 1176.45 MHz - the whole array retuned there; GPS L1 isn't
received meanwhile).** BPSK, 1023-chip C/A-family Gold codes (PRN 1-14; G2
delays 448 379 142 183 273 637 970 739 800 871 319 242 1011 1000 =
ISRO-IRNSS-ICD-SPS-1.1 Table 7), 50 symbols / s (25 bit/s through the K = 7
rate-1/2 code, G1 first), 600-symbol subframes: the 0xEB90 sync word, a
73 x 8 block interleaver, CRC-24Q over bits 1-262. The receiver finds the
symbol edges by energy (as GPS's bit edges), the sync word (+-, so the
Costas loop's 180 deg ambiguity resolves itself; a half-cycle slip later is
seen at the next sync), de-interleaves, Viterbi-decodes and checks the CRC.
TOWC x 12 s is the start of the NEXT subframe; the 10-bit week is IRNSS
week = GPS week - 1024 (its era 2019-04-07 .. 2038-11-20).

- SF1 + SF2 (one set: SF1's toc = SF2's toe): the LNAV-like ephemeris /
  clock with NavIC's own field sizes (dn / Omega-dot 2^-41, the harmonics
  2^-28 / 2^-4 ...), the same Kepler model as GPS (WGS 84 constants, no GEO
  special case); the group delay of an L5-only user = gamma x TGD, gamma =
  (f_S / f_L5)^2 = 4.48703 (ICD 6.2.1.5). An SF1 / SF2 idle pattern (Alert
  set, alternating bits - a satellite that sends no ephemeris) is shown as
  "no navigation data (idle)"
- SF3 / SF4 messages: MT7 almanacs (-> the aided acquisition of the
  others), MT9 / MT26 time offsets (NavIC - GPS, UTC, leap seconds - the GPS
  time fact uses them when no GPS satellite gave its page 18), MT11 EOP +
  ionosphere, MT18 text (an event; ASCII assumed - the ICD doesn't say), MT5
  / MT14 / others counted. The SF3 / SF4 idle pattern (its CRC wrong on
  purpose) is recognised by its 220 alternating bits
- Tracking: GPS C/A's loops, with NavIC's `SigDef::pull_refine`: a satellite
  found in a search's coarse 500 Hz bins (the interpolated peak up to ~60 Hz
  off - more than the pull-in's 5 ms FLL holds) has its carrier refined from
  neighbouring code periods first, and a tracked satellite with C/N0 but no
  phase lock for 3 s (a false lock 50 / 100 Hz off) gets its carrier refined
  and moved there (*False locks*)
- Ionosphere: GPS's Klobuchar (scaled to the carrier) whenever a GPS
  satellite gave it; on L5 there is no GPS, so NavIC's own MT11 model (the
  GPS formulas, coefficients fitted over India, the delay AT L5). Away from
  India its amplitude polynomial is extrapolated: at New Zealand's
  geomagnetic latitude the 2026 coefficients give a negative amplitude ->
  only the model's 5 ns night value (little correction, none wrong)
- A fix from NavIC alone needs 4 satellites with an ephemeris. In October
  2026 only I02, I09, I10 broadcast ephemerides (IGS data) - nowhere enough;
  from New Zealand only I10 (NVS-01, GEO 129.5 E, az ~300 deg el 22-28 deg)
  and I05 (IGSO 111.75 E, up to 34-39 deg) are up. What NavIC L5 gives
  there: two fixed-direction references for the array (a DoA per satellite)
  and an L5-band interference monitor
- Spoofing: the generic checks plus NavIC's own hints (subframes out of the
  SF1-SF4 order, a NavIC - GPS offset far from a few ns). "Two signals of one
  PRN" counts only when a second search right after the first finds the
  second signal again where it was (the core's rule for every signal beside
  other lists, found on NavIC first): every NavIC satellite's Doppler lies
  inside the others' +-1.5 kHz second-signal search (GEO / IGSO), and their
  summed cross-correlations give one-off peaks just over the threshold
- DME / TACAN (the band monitor; only where the VFO's 2.4 MHz overlaps
  962-1213 MHz - on L1 such pulse pairs stay a jammer's "pulsed"): the
  ground replies of channels 89X / 90X (1176 / 1177 MHz) lie inside the L5
  window, 88X / 91X just outside. Their Gaussian pulse pairs (12 us apart
  X, 30 us Y) are an interference kind of their own, "pulsed (DME/TACAN)" -
  "aeronautical replies, not a jammer", its J/N the average power's (their
  duty cycle is ~2 %: a nearby station still reads as jamming when its
  average J/N is >= 10 dB, which it then does to NavIC). Each station is
  told apart by its pulses' carrier (whole MHz) and gets a talker of its own,
  "DME/TACAN 1176 MHz", with its bearing from its pulses (by carrier: two
  stations, two bearings); its spectrum line is not a CW

**L1 SPS (band `L1`, beside GPS; NVS-01 = I10).** Whether NVS-01 still
transmits L1 in 2026 is NOT known (observed in June 2023; no IGS station
records it). It is therefore searched only once the receiver has its own
fix (from GPS) and only around the Doppler NVS-01's geostationary slot
(129.5 E) gives there (+-300 Hz; the core's `AcqAid::FIX` with a nominal
orbit) - never blind, never with the slot under the horizon (nowhere west
of ~55 E / east of ~205 E at the equator), again every 5 s after a miss:
GPS's cold start keeps the whole acquisition budget (before, the blind 10
ms BOC searches - ~30 GPS searches each - slowed a GPS first fix 40 -> 52 s
and found NVS-01 about once a minute). PRN 10 only (I11 = NVS-02 is stranded
in GTO, I12-I14 not launched). Pilot on I (IZ4 code x the 1800-chip
overlay, the loops' component), data on Q (IZ4 code, 100 symbols / s), both
sine BOC(1,1) (their BOC(6,1) parts lie outside 2.4 MHz). 18 s frames: SF1
= the TOI (BCH(52,9)), SF2 = a CNAV-like ephemeris + clock (A_ref 42164200
m + dA, A-dot, delta-n-dot; the pilot user's group delay TGD - ISC_L1P, or
TGD alone with RSF 0), SF3 a message (MT17's NavIC - GPS offset and leap
seconds read), LDPC + CRC-24Q. The frame starts where the receiver found
the overlay's chip 0 (ASSUMED - the ICD says only "time synchronised"); the
interleaver's orientation isn't settled (the L1 ICD 5.4 read literally, or
the GPS-L1C-like transpose Pocket SDR uses): both are tried, with both data
polarities, and the one whose LDPC + CRC pass is kept (the table's details
say which). Time = ITOW x 7200 + (TOI - 1) x 18 s (TOI counts the next
frame). In the fix NavIC has a receiver clock of its own (the NavIC - GPS
bias in Receiver clock).

## Galileo E1 (OS + I/NAV + OSNMA)

Galileo's open service on E1 (1575.42 MHz, the same L1 VFO as GPS): the E1-B
data component (I/NAV) and the E1-C pilot (CS25 secondary code), tracked as a
band-limited sine-phased BOC(1,1) replica, with each satellite's ephemeris /
clock in the fix and its **OSNMA** navigation-data authentication. `gal` on by
default; `codes_gal_reg.cpp` registers the E1-B / E1-C codes, `nav_inav.cpp`
the I/NAV decoder, `osnma.cpp` / `crypto.cpp` the authentication.

- **Tracking**: E1-B + E1-C enter the one carrier in phase, the pilot with a
  minus sign, half the power each (ICD Eq. 11; the BOC(6,1) part of CBOC lies
  outside the 2.4 MHz). The CS25 25-chip secondary on the pilot is synced and
  wiped like the other secondary codes. Acquisition gates the **E20 false
  acquisition** (~1.2 kHz from a real E-PRN): an E1 channel that decodes no
  I/NAV page within 30 s and has no ephemeris / almanac, below 36 dB-Hz, is
  dropped and its Doppler remembered for 10 min so the search doesn't lock
  onto it again (`receiver.cpp`, `nopage_`).
- **Slots beside the other systems** (`victim_of`, every system): a satellite
  without an ephemeris but on its way to one (bit / page sync, tracked under
  60 s) is not given up for a newly found satellite of another system, and no
  system is cut below 4 satellites for one (`ON_WAY_MS`, `KEEP_MIN`); a pass
  of a list in which none of its satellites could get a slot is not counted
  (the same pass again a second later - it used to move the list on to its
  deep passes at a quarter of its share). In the every-system sky the first
  Galileo satellites took four GPS ones 4-20 s in (one 1.3 s before its
  ephemeris): the first fix had 7 satellites, HDOP 2.6 (before Galileo: 12,
  1.1); now 10, HDOP 1.3, and Galileo joins as the GPS ephemerides are in
- **I/NAV** (`nav_inav.cpp`, 250 sym/s on E1-B): page part = sync(10) + 240
  coded symbols (rate 1/2 K=7 convolutional, G2 inverted, 30x8 interleaver),
  CRC-24Q over the 196 covered bits of the even + odd page; word types 1-5
  (ephemeris / clock, BGD(E1,E5b) for the single-frequency E1 user, SISA,
  health / DVS, ionosphere), 6 (GST-UTC), 7-10 (almanac + GGTO), 0 (spare,
  GST). GST = WN (from GST week 0, GPS week 1024) + TOW. The ephemeris is the
  Galileo Kepler set; no NeQuick-G - the GPS Klobuchar ionosphere is used when
  present. Fix: a Galileo receiver clock of its own (GGTO / the GPS - Galileo
  inter-system bias in the least-squares fix).
  - **Page sync**: locked only where the 10-symbol sync pattern comes again
    250 symbols later with the same polarity (all 10 symbols' signs) and the
    part between decodes (Viterbi, zero tail). Before the first page that
    passes its CRC, 2 bad parts or 2 failed CRCs in a row drop the lock; after
    it the sync's correlation over the last 8 parts is watched - under a
    quarter of their energy (a lost lock, a half-cycle slip of the PLL that
    inverts the data) it searches again. A false sync used to hold a channel
    for good: 27 of 468 channel starts of the official test vectors decoded
    no page, and a polarity flip stopped a channel's pages until it was lost
  - **Week**: WN from word 5 / 0; across GST's week turn the week is carried
    by the TOW's wrap until the next word with a WN
  - **Ephemeris**: words 1-4 with word 5 (health, data validity, BGD) of the
    same sub-frames - none with an unknown health
  - **Almanac**: SV1 of a batch = words 7 + 8 (t0a from word 7), SV2 = 8 + 9,
    SV3 = 9 + 10 (t0a from word 9), only within one batch (the words <= 20 /
    45 s apart; the ICD's nominal schedule sends 7 / 8 in the even, 9 / 10 in
    the odd sub-frames). Words of two batches were paired before: positions up
    to 59 000 km off
  - **GGTO**: the "Receiver clock" fact shows "Galileo - GPS time +x ns (GGTO
    broadcast +y ns)", both GST - GPST (the fix's bias was printed with the
    opposite sign until 2026-10-23 - the B1C / NavIC figures quoted further on
    were measured with it); more than 300 ns from the broadcast GGTO for 10
    fixes in a row is a spoofing finding (weight 1, "one system's time
    disagrees": a spoofer faking one of the two systems)
- **OSNMA** (`osnma.cpp`, fed page by page by the I/NAV decoder): the open
  service navigation message authentication - DSM-PKR (a public key with a
  Merkle proof), DSM-KROOT (ECDSA P-256 / P-521 over the chain root), the
  TESLA key chain, the MAC tags (ADKD 0 ephemeris / clock, 4 GST-UTC / GST-GPS,
  12 slow-MAC), MACSEQ, and the time-synchronisation rule. **Trust anchors**:
  the compiled-in operational Merkle root (832E15ED...) and the roots given in
  `osnma_root` (comma / space separated: the next tree's root the GSC
  publishes before a Merkle-tree renewal, or a test chain's); a public key
  enters only through a Merkle proof against one of them, a DSM-KROOT only
  with such a key, tags / keys only through a verified DSM-KROOT. Changing
  `osnma_root` rebuilds the engine but keeps each root's PKID floor (no going
  back to an older key).
  - **Per satellite** ("OSNMA authenticated" event, the table, the summary's
    count): an ADKD 0 tag verified for the ephemeris / clock in use (its
    IODnav) within the last 180 s, or an ADKD 12 one within 480 s, never data
    stamped after the receiver's time; re-checked every second, so it ends
    when the tags stop or the chain is revoked / Don't use / an alert is
    broadcast (the flag used to stay set: the chain-revocation, key-revocation
    and alert vectors kept 24-25 satellites "authenticated"); two failed tags
    in a row mark it FAILED
  - **A new data set** (a new IODnav, every 10 min or so): the satellite's
    new ephemeris / clock is in use at once and is NOT authenticated until
    tags over it verify. The tags come in the sub-frame after the new words
    are complete and their TESLA key one sub-frame later (the OSNMA SIS
    ICD: a sub-frame's tags are checked with the next sub-frame's key), so
    ~65-95 s; the roof measured ~95 s, the key-window capture 93-94 s. Meanwhile
    the satellite reads "re-verifying new navigation data (IODnav n was
    authenticated) - in use, not authenticated yet" in its table row and
    is counted apart in the status: "2 satellite(s) authenticated, 4
    re-verifying new navigation data · PKID 2, chain 1" (before, the count
    simply fell to 1-2 every 10 min and looked like a loss). It stays in
    the fix as any satellite does: OSNMA never removes a satellite from
    the fix, and nothing unauthenticated is shown authenticated. Not
    verified within 4 min: plainly not authenticated, logged ("new
    navigation data, IODnav n, not authenticated within 4 min (IODnav m
    was) - in use, unauthenticated")
  - **The log** says each change of a satellite's state: the first "OSNMA
    authenticated"; "authentication lapsed, IODnav n unchanged, for 30 s"
    (the same data no longer covered by a verified tag in 3 min, or the
    status no longer allows it - a lapse shorter than 30 s, e.g. a page or
    two lost to a calibration burst, isn't logged); "authenticated again
    ... after N s without" (always, after a logged lapse); and the routine
    re-authentication after new data ("authenticated again (ADKD 0,
    IODnav n: new navigation data, verified 94 s after it came)") at most
    once per satellite per 10 min. The tag counts are their own fact,
    "OSNMA tags: N verified, M failed" (shown once a tag is checked; a
    failed one is also a spoofing finding)
  - **Spoofing findings**: a failed tag / key / MACSEQ, keys that disagree, a
    DSM-KROOT or DSM-PKR that fails verification - weight 3, every one (genuine
    broadcasts gave none in ~430,000 tags - *Tests*, real data), held 45 s (DSM
    failures 90 s) so a one-off failure doesn't only flash; a failed DSM that
    is still being broadcast is found again every sub-frame it comes (a note
    every 10 min). A tag / MACSEQ failure in a MACK whose Tag0 verified NMAS =
    Don't use is a note, not a finding: the system itself says nothing is to be
    used then (the genuine 13 Dec 2023 revocation: the revoked chain's last
    MACK's MACSEQ failed while its tags verified with the next chain's key; a
    spoofer can't make such a Tag0). A DSM-PKR of a tree whose root isn't known, during a
    verified Merkle-tree renewal (NMT, CPKS 6), is a note ("add the new tree's
    root to osnma_root"), not a finding. **OSNMA absent** (weight 2), only
    with a receiver time (time level >= 1), sub-frames arriving and no Don't
    use / alert: (a) the chain in force and nothing authenticated for 5 min
    (12 min while only the slow MAC applies) since the chain / the last
    authentication / the keys began, while either TESLA keys are verified all
    along (no gap over 2 min: the MACKs arrive complete enough to check tags -
    pages LOST to a weak signal or a station log's gaps make no keys, no
    finding then; a stale header - no recent DSM-KROOT - none either) or the
    OSNMA fields are WITHHELD: pages received with a valid CRC (not the dummy
    message) but their field zero on at least half of the last 10 processed
    satellite sub-frames with OSNMA (>= 6; fact "OSNMA withheld"). The TESLA
    key is the same on every satellite, so stopping it means withholding a
    page on all of them - one page zeroed everywhere stops the keys and, with
    the DSM's last byte, the DSM-KROOT: then neither "no keys" nor "stale"
    excuses it. Genuine broadcasts: at most 8 of 39 in 5 min (satellites
    taking up OSNMA, page 1), otherwise ~0.5 % spread over the pages; (b)
    OSNMA received within the last 30 min but no satellite carrying it for 5
    sub-frames ("stripped": weight 1, 2 after 10 min - the satellites sending
    OSNMA hand over now and then, and in the Galmon logs no tracked satellite
    carried it for 60-90 s seven times in 10 days). OSNMA that was never
    received gives no finding (a region / time without it, or a spoofer that
    stripped it from the start)
  - **State**: the engine (keys, chain, PKID floors, what is authenticated)
    lives in `NavCtx::kept_state` - a decoder reset (a retune, RESET) doesn't
    lose it; `osnma` off only stops feeding it
  - **Chain expiry** ([SIS] 5.5.3): a TESLA chain is dropped once the NMA
    header has carried ANOTHER CID for 15 min - minutes with no OSNMA
    received at all (the one satellite sending it set or lost) don't count;
    and a DSM-KROOT repeat whose chain is gone (dropped meanwhile) brings it
    back. Until 2026-12-16 15 min without any OSNMA sub-frame dropped the
    chain in force and the repeats only re-checked the status: a 34 h live run
    on the roof read "stale (no recent KROOT) · PKID 2, chain -1" beside 3334
    tags verified (about an hour's worth at 3-4 senders: most likely the hour
    after one DSM-PKR window, then nothing - not proven on that run's data).
    Test: `tools/osnma_replay.cpp` feeds the engine a decoder's page log
    (`GNSS_OSNMA_PAGES=<file>`) again, with OSNMA zeroed on every page for a
    stretch: a generated 5-satellite sky (1500 s, the test chain) zeroed from
    250 to 1200 s - before, chain -1 from the 15th minute on and no tag after
    OSNMA came back (135 tags at the end); now the chain is kept and the tags
    resume (290 at the end, 0 failed); each half of the fix alone recovers it
    (the repeat alone at the next DSM-KROOT, +130 s). Unchanged without the
    gap (1275 tags, both builds)
  - **Status ("OSNMA" fact) and the public key's 6-hour wait**: OSNMA comes
    from a subset of the Galileo satellites ([SIS] 1: on the roof 1-3 of the
    3-5 tracked; E07 / E08 send none). A receiver needs the public key first,
    and the key is broadcast only in the DSM-PKR: for 30 min every 6 h,
    starting 00:00, 06:00, 12:00 and 18:00 GST (GPS time, UTC + 18 s; [SIS]
    5.4). The rest of the time the satellites send the DSM-KROOT, which can't
    be checked without the key. So a receiver started just after a window
    waits up to 5.5 h before anything can be authenticated. The fact says
    what it has and what it waits for: "waiting for the public key - the
    public key is broadcast 30 min every 6 h: next at 18:00 GST, in 4 h 38
    min · DSM-KROOT complete, needs PKID 2 · 2 satellite(s) sending OSNMA: E02
    E14" (the senders named while 8 or fewer)
    (in the window: "being broadcast now (until 12:30 GST): DSM-PKR 5 of 13
    blocks"); "public key held, waiting for the key chain: DSM-KROOT 5 of 8
    blocks · ..."; "suspended: the key chain's status not re-checked for N min
    (a DSM-KROOT is needed hourly) - ..." (was "stale (no recent KROOT)").
    One block per satellite per 30 s sub-frame: a DSM-KROOT of 8 blocks takes
    4 min from one sender with no lost sub-frame (the roof capture, 2026-12-16:
    E02 at 31 dB-Hz alone, blocks 2 and 3 short of a byte after 20 min; with
    E14 and E27 as well, complete at 245 s). " · PKID p, chain c" only with a
    chain; "PKID p" alone otherwise (was "chain -1")
  - **What OSNMA needs on a real sky** (the roof, one L-band patch on CH0,
    two tap captures of 2026-12-15, decoded offline at 35fbdf1e):
    - The public key comes only in the 30-minute windows from 00:00, 06:00,
      12:00 and 18:00 GST (GPS time, about UTC + 18 s). Within a window the
      satellites alternate the DSM-PKR (13 blocks, about 5 min per pass)
      with the DSM-KROOT (8 blocks, about 4 min). Each satellite sends one
      block per 30 s, and satellites in step with each other send the same
      block.
    - A receiver that is running when a window opens needs one clean 5-min
      DSM-PKR pass for the key. Started inside one, as in the capture (12
      min into the 18:00 window, 4 satellites sending OSNMA: E13, E21, E26,
      E27): key verified after 11 min (652 s), key chain 30 s later, all 4
      satellites authenticated at 683 s, 281 tags by 21 min, none failed.
      The first pass missed 2 of the 13 blocks, the second pass completed
      them.
    - The key chain's root (DSM-KROOT) takes about 4 min from one sender
      that loses no page. In the 13:15 UTC capture (outside any window) one
      weak sender (E02, 31 dB-Hz) did not complete it in 20 min: 2 bytes
      were missing. With three senders (E02, E14, E27) it was complete after
      245 s. Without a key from the window, nothing authenticates either way.
    - Coherent mode's calibration noise bursts (every ~301 s) cost every
      satellite one page of the 30 s sub-frame they fall in. In the window
      capture that cost the first pass its 2 blocks (one 2 bytes short, one
      lost when E21 lost lock), which delayed the key by about 5 min.
    - With ONE antenna, coherent mode gains nothing. Independent mode has no
      calibration bursts: the field measured it on this roof with no
      dropped input and 10 satellites in the fix (the orchestrator's field
      run, 2026-12-15).
    - Live, the 00:00 GST window of 2026-12-16 (the roof, coherent mode,
      build f68d3719, the receiver running when the window opened): DSM-PKR
      6 / 10 / 12 of 13 blocks at 00:01 / 00:02 / 00:04:00, the key
      verified at 00:04:19 - one clean pass, 4 min 19 s - and the DSM-KROOT
      (DSM ID 4) with the chain at 00:04:49. Authenticated at 00:04:49-50:
      E31, E23, E33, E19, E26 (E33 sent no OSNMA: other satellites' tags
      cover its data); E07 at 00:07:19 (ADKD 12, the slow MAC), E29 at
      00:17:50; the next DSM-KROOT (ID 5) at 00:09:19. 7 satellites sent
      OSNMA (E07 E16 E19 E23 E26 E29 E31), 12 calibration bursts, no tag
      failed all hour. The count fell to 1-2 at 00:10:46, 00:20:47 and
      00:30:46 and came back ~95 s later: new data sets (IODnav) being
      verified, not a loss (E23 and E33, keeping theirs, stayed
      authenticated) - the status now says so (*A new data set*, above).
  - **Time source** (`osnma_cold_start`): OSNMA needs a coarse receiver time
    within 15 s to stop replay. Live, that is the PC clock (NTP; `pc_clock`).
    Playing a recording, the wall clock is not the scene time - set
    `osnma_cold_start` (and `pc_clock` off) to take the receiver's OWN decoded
    GNSS time as the coarse time (a cold start with no NTP; a replayed signal
    is then not caught until a trusted clock is available). It is the time of
    the fix's own receive sample (it was paired with the moment the fix was
    read, up to 10 s later - behind, the unsafe direction for TESLA), in the
    next week once the fix is past the week's turn
  - **Options**: `osnma` (on), `osnma_root` (above), `osnma_cold_start`
    (above).

### Tests (Galileo)

2026-10-23, after the independent verification's fixes (before = a894998, the
build it verified):

- **Self-test** (`GNSS_SELFTEST=1`): `codes_gal` (E1-B / E1-C PRN 1-50
  CRC-checked against the ICD attachments, 2046 ones each, CS25),
  `nav_inav` (word 1-10 + Eph + almanac round trips, the almanac's batch
  pairing), `crypto` (SHA-256 / 512 / SHA3, HMAC, AES / CMAC, P-256 / P-521),
  `navdec` (13 signals) - every module ok (0 failed).
- **Official GSC OSNMA test vectors** (Receiver Guidelines Annex B; read from
  a local copy, not in the repository), all 18 configurations through the
  plugin's own path (I/NAV page feed, each with its trees' roots and keys,
  every satellite a random polarity and start): 0 tag / key failures; every
  page of every satellite decoded (46 774 per vector, pkrev_step2 46 770;
  before 27 of 468 channel starts decoded nothing); no false finding (before
  "OSNMA absent" on 10 vectors and an NMT DSM-PKR "failure"); the chain
  revocation, key revocation and alert vectors (crev_step1, pkrev_step1,
  oam_step1 / 2) 0 satellites authenticated (before 24-25); nmt_step1 / 2 with
  both trees' roots = the engine fed directly; the almanacs within 3.9 km of
  the ephemerides (before up to 59 199 km off)
- **Adversarial** (configuration_1 edited): OSNMA stripped at 600 s ->
  authenticated 24 -> 0 by 720 s and "OSNMA was received N min ago but no
  satellite carries it now"; navigation data stripped -> 0 at 660 s; forged
  navigation data -> 0 authenticated, 20 FAILED (before 3 / 21); the signal 10
  s late fine, 20 / 30 s late -> slow MAC only, no false finding, 200 s ->
  nothing processed; no receiver time -> the fact says so; Es/N0 6 / 3 dB fine
- **Withholding, on genuine pages** (the July 2025 Galmon pages, 14 h, from 8
  h on every satellite's pages changed and their CRC recomputed - a spoofer
  re-encodes them; the adversarial verification's attack): the last page's
  OSNMA field zeroed (the TESLA key's last bits, the DSM's last byte) ->
  authenticated 9 -> 0, "OSNMA withheld: 38 of 38 satellite sub-frames in 5
  min ... mostly page 15" from +97 s and "OSNMA absent ... withheld" (weight 2)
  from +6 min to the end (5.9 h); before: nothing (the key gate) - and the
  build before that from +6 to +56 min only (then "stale" stopped it). MACK
  zeroed, HKROOT kept -> "TESLA key FAILED" (3); the whole field zeroed ->
  "stripped" (1, 2 after 10 min); unchanged -> no finding. The genuine sets:
  no finding, the withheld window's most 8 of 39 (July 2025) / 4 (December
  2023)
- **Page sync**, Monte Carlo on configuration_1 (12 seeds x 26 satellites =
  312 channel starts per level, random polarity / start / noise): channels
  that decoded nothing 0 at every level (none, 10, 6, 3, 0, -2 dB Es/N0;
  before 7 / 11 / 28 / 53 at 6 / 3 / 0 / -2 dB); pages at 6 / 3 / 0 / -2 dB
  561 273 / 561 154 / 552 782 / 265 180 (before 548 695 / 541 498 / 503 849 /
  221 748); every satellite's data inverted at 1200 s (a cycle slip): 46 722
  pages (before 15 574). Across GST's week turn: 0 pages with a wrong week
  (before 6)
- **Signal, end to end** (`tools/gnss_gen.cpp` scenes, 5 antennas r 0.08 m
  unless said, offline `decoder --file`): Galileo + GPS at 47 N 8 E and at
  Auckland, Galileo alone: fixes within 1 m, bearings within 0.3 deg up to 65
  deg elevation (*Limits*: E01 at 75 deg, E12 at 80 deg); Galileo - GPS time
  -3.2 / -4.0 ns with GGTO 0; `--gal-ggto 100`: +99.3 ns against the
  broadcast +100.0; `--gal-ggto 100 --gal-ggto-bcast -900`: "suspicious:
  Galileo - GPS time +996 ns off the broadcast GGTO"; across the week's turn:
  GPS time week 2391 TOW 39 (the generator rolls WN / TOW over now)
- **OSNMA on the signal** (the generator's test chain, `osnma_cold_start`):
  one antenna, 9 Galileo, 300 s: every satellite authenticated at 160 s, 274
  tags, 0 failed; the playback entry's sky (3 antennas r 0.055 m, 10 Galileo +
  2 GPS, the other systems off): DSM-PKR at 131 s, DSM-KROOT 161 s, the 10
  authenticated from 160 s, 180 tags, 0 failed, fix 0 m from the station,
  bearings within 0.3 deg, no finding (every system on: authenticated at 190
  s). Forgeries (one antenna, 7 Galileo, 260 s): `tag` / `nav` -> SPOOFING
  LIKELY; `key` / `replay` -> "TESLA key FAILED", LIKELY; `kroot` -> "a
  DSM-KROOT that FAILED verification is still being broadcast", LIKELY;
  `strip` without a spoofer -> no finding (never received - *Limits*). The
  Galileo spoofer (+6 dB, 3 km north, OSNMA stripped from its copies): LIKELY
  at 20 s, every satellite and the spoofer at 300 deg, the fix 3.0 km off
- **OSNMA chain, page level** (the generator's fields straight into
  `osnma::Engine`): every forgery gives its verdict; with `--spoofer` only the
  spoofer's copies are forged; 7 satellites with one not tracked complete
  their DSMs (before never: the DSM blocks' rotation repeated the same
  satellites); a forged DSM-KROOT is found again 11 times
- **Every system in one sky** (35 satellites, 5 antennas, 60 s, Auckland): the
  first fix at 22 s 10 satellites, HDOP 1.3 (before 7, 2.6; before Galileo 12,
  1.1); at 60 s 12 in the fix (6 GPS, 4 Galileo, 2 QZSS), HDOP 1.2. With `gal`
  off: the first fix as before Galileo (12, HDOP 1.1); BeiDou's satellites,
  kept out while the GPS ones are on their way to an ephemeris, are found at
  55-58 s (31-37 s before - their first fix comes later)
- **GPS regression**: with the other systems off, and with only Galileo off,
  12 / 12 scenes identical to a894998; with every system on 11 / 12 (Tokyo's
  gps-sdr-sim scene: one QZSS search false alarm fewer)
- **Debug playback**: both entries generated by `make_testsignal.py` (Auckland)
  and decoded offline with their options: `gnss-gal-osnma-sky` (2.88 GB, 128
  s to make) - fix at 33 s, PKR 131 s, every Galileo satellite authenticated
  from 160 s, E01 319.7 / E11 199.9 / E19 60.0 / E30 80.0 / G05 290.0 / G25
  110.0 deg; `gnss-gal-spoofer` (960 MB, 52 s) - LIKELY at 20 s, the Spoofer
  and every satellite at 299.9-300.3 deg
- **bladeGPS** (`galileo-e1`, a third-party simulator - not in the repository,
  75 s, one antenna): the decoded ephemerides = the RINEX it encoded (126
  fields, all within half an LSB), the measured Dopplers = an independent
  prediction from that RINEX within 6 Hz (azimuth / elevation within 2 deg),
  but its pseudoranges are 0.1-0.6 ms off each other: the fix 122 km (before)
  / 461 km (now) from the station, "SPOOFING LIKELY". ~95 % of the residuals
  fit one ~450 s offset of the code's geometry against the carrier's - the
  simulator's: on four real recordings (*Real recordings* below) the decoded
  Galileo transmit times sit within +-0.4..7 m of the truth
- Real E1 recordings (Pocket SDR 2022, ION GNSS+ 2017): the E1 satellites
  acquire and track (E02 / E07 / E08 / E12) and the pilot's CS25 syncs within
  ~1 s; the 1.5-2 s snippets hold no full page set, so no decoded ephemeris
  from them (expected) - the longer ones below do. gps-sdr-sim L1 scenes give
  the GPS fix as before.

## Which tuners receive (the array)

In coherent mode kraken_doa gives the plugin every tuner of the VFO, but the
**array is the set of tuners that receive the satellites** (`array.cpp`). A
KrakenSDR with ONE GNSS antenna on CH0 hands over five tuners, four of them
open. Before this check the open tuners made every satellite's signature
antenna 0's alone, so 17 PRNs read "from ONE direction (1.00 alike)" and the
verdict was SPOOFING LIKELY. Their noise, 8-9 dB under the amplified
antenna's, also read as a coherent source ("+1.7 dB J/N"), which gave
"wideband noise" / "swept (chirp)" interference and anti-jam on. All of this
came from the roof Pi's 5-tuner capture: one L-band patch on CH0.

How it is judged: from what the plugin already measures. Each tracked
satellite's capture (its prompts on every tuner, 50 ms a second) gives every
tuner's own SNR of that satellite against that tuner's noise. These are
summed over the captures of satellites at >= 33 dB-Hz, with a 60 s memory.
A tuner within -12 dB of the best one receives; it drops out under -15 dB.
The first decision comes after 4 captures (about the first second of
tracking) at -13.5 dB. Until then every tuner counts and the checks that
need an array wait. The fact **Array** says what was found: "1 of 5 tuners
receive the satellites (CH0) - the direction checks and bearings need 2+
antennas: one-antenna checks only; the satellites on CH1 -32 dB, CH2 -35 dB,
CH3 none, CH4 -43 dB under the best antenna's", or "5 antennas, every tuner
receives the satellites".

**The tuner that tracks.** Searches and tracking run on one tuner's
samples (with anti-jam on: the array's weighted sum, kept at that tuner's
gain and phase). That tuner is CH0, unless another one is 3 dB stronger
in noise power: an active antenna's amplifier shows 8-9 dB over an open
tuner. A dead CH0 used to leave the receiver with nothing tracked at all,
and so with no array judged. If that tuner is shown deaf and the array
isn't judged yet, it moves on to the next tuner by power, round robin.
Deaf means: the GPS / QZSS / SBAS list's deepest pass (on B1I, G1 or L5:
that band's own signal; the longest
integration over the most satellites) ran on that tuner, nothing was found
and nothing came near the threshold in any list, and no channel is tracked
or on probation. A find or a near-miss starts the count again. That pass
takes ~45 s, so on tuners alike in power it moves about once a minute. This is said once: "No satellite found
on CH0: tracking tries the other tuners in turn". Once the
array is judged, the tracking tuner stays as long as it receives. If the
array leaves it out, it moves to the strongest tuner that receives
("Tracking moves from CH0 to CH2 ... they are acquired again"). Measured:
- a 5-tuner spoofer scene with CH0 and CH4 replaced by their own noise
  -8.5 dB: before, nothing was tracked; now "from ONE direction" at 10 s on
  the 3 antennas left (CH0 alone dead: at 7 s);
- the roof's 5-tuner capture with the antenna moved to CH2: before, nothing
  was tracked; now 18 satellites, a fix, "1 of 5 tuners receive (CH2)";
- with the antenna on CH0, the output is identical to before;
- all five tuners open: one line, and no more decode time than before
  (first move at 85 s, then 108 s and 161 s: a near-miss on noise at 60 s
  started the count again);
- the gate's weak-GPS sky (28-33 dB-Hz, every tuner alike) with the
  near-miss re-search off (`GNSS_NEAR=0`): the one-pass rule moved the
  tuner at 4.3 s, which threw away the collected samples and the deep pass,
  and the first fix came at 110 s. Now it stays and the fix comes at 52 s.
  With the re-search on: 46 s, as before.

Which tuners receive is a property of the antennas and cables, so a band
change keeps it: the tracking starts on the tuner where a satellite was
last tracked, and the Array row keeps its judgement (marked "as judged
before the band changed") until a satellite is tracked on the new band.
If that tuner hears nothing on the new band, the round over the other
tuners starts as above. On the roof Pi (one patch on CH0), L1 -> L5 -> L1
used to go round four open tuners first: nothing tracked for 119 s, the
first fix at 178 s. Offline, the same round trip: the first satellite 1 s
after the return, the first fix at 32 s, 10 tracked at 11 s - a cold
start's 1 / 35 / 11.

What follows from it:

- **Fewer than two receiving tuners = no array.** No one-direction or
  direction check, no signature comparison of two signals, no in-band
  signal finding, no satellite bearings (talkers), no audit acquisitions
  (they exist for the one-direction check), no power inversion
  ("Anti-jam: standby (notches only: one antenna receives)"), no "DoA near
  the zenith". The monitor and the receiver treat the receiving tuner as a
  one-antenna installation. Captures continue only every 10 s per
  satellite, so an antenna plugged in later is noticed.
- **Two or more receiving tuners**: those are the array. The monitor's
  covariance, the coherent J/N, power inversion (w = R⁻¹e₀ over them; 0 on
  the others), the signatures and the bearings all use them. Talkers
  still carry every tuner's covariance (kraken_doa's MUSIC takes the
  VFO's tuners): the open ones get zero cross terms and a small noise.
- The coherent J/N (monitor and receiver) is taken from the
  **diagonal-normalised** covariance (each antenna's noise scaled to 1).
  With unequal noise floors (an open tuner 9-12 dB under an amplified
  antenna) the raw eigenvalues read a coherent source of +1.4..+5 dB that
  isn't there. The normalised one reads only what is common to the
  antennas: a leak of -40 dB reads -23 dB.

Measured: the open tuners read -32..-43 dB under CH0 on the roof Pi's
capture (estimator noise; the leak there is <= -56 dB). The self-test
`array_rx` draws 120 installations from the envelope of real input: 2-8
tuners, 1-4 of them antennas (any tuner; besides the best each 0-10 dB
weaker), open tuners 0-12 dB quieter fed a leak of -70..-40 dB, 8 satellites
at 30-52 dB-Hz. After 2 s it must find exactly the antennas, and nothing may
change for the next 30 s. The open tuners read -29..-36 dB there. The test
catches these mutants: limits -27 / -30 dB (it admits open tuners), limits
-6 / -9 dB (it drops a 10 dB weaker antenna), no noise subtraction,
antenna 0's noise for every tuner, a hysteresis that keeps an antenna only
above -3 dB. It does not catch an immediate first decision (harmless: a
second's 8 captures come before the first decision anyway).

## Jamming detection

Every 0.25 s of input (`monitor.cpp`), on the raw antennas:

| measure | what it tells |
|---|---|
| band power over the learned floor | any rise (the floor follows a lower level at once, a higher one only while the antennas see noise) |
| antennas' covariance: eigenvalues | receiver noise is independent per antenna, a transmitter isn't: λ1 against the noise eigenvalues = the J/N of the strongest source **without any learned floor**, the number of sources (the receiving antennas only, each scaled to its own power - *Which tuners receive*) |
| spectrum, 1024 bins (2.3 kHz) | narrowband lines: frequency (to ~0.1 bin), width (within 25 dB of its peak), J/N each |
| envelope spectrum (8 x 8192 samples) | periodic pulses: a sweep through the band (PPD / "car jammer") or pulses, and their rate - a LINE: its strongest bin (Hann segments) over the median of its own +-40 bins, >= 60 |
| inside the pulses | the instantaneous frequency's slope (a slow sweep's rate) |
| kurtosis E\|x\|⁴/(E\|x\|²)², clipping | noise 2, CW ~1, pulses more; against the quiet band's own (learned while the power is within 0.4 dB of the floor); ADC overload ("the receiver is SATURATED") |
| 100 us blocks' power (antenna 0) | their median over the floor: one antenna's excess that bursts don't move |

Classified as **CW / narrowband** (lines), **swept (chirp)** (periodic
pulses whose spectrum - a comb at the sweep rate - spans the band, or a
slope), **pulsed** (periodic pulses bunched around a carrier), **pulsed
(DME/TACAN)** (L5 only: aeronautical replies - *NavIC*), **wideband noise**
(excess power, flat), **in-band signal** (a coherent source -6..0 dB under
the noise). A kind changes only after 3 evaluations in a row. A kind without
a line needs an excess of at least -6 dB (no "J/N -99.0 dB" any more).

**One antenna** (or one receiving tuner): the excess is the band's power over
the learned floor, and a real sky moves it. On the roof Pi's captures there
were short bursts and a slow power wander of +0.4..+3 dB, J/N -6..-1 dB.
Before, that gave "in-band signal" / "swept (chirp), every 568.9 us"
events every few seconds (the old envelope test - peak over the median of
2-400 kHz - read 9-56 there: the wander's 1/f slope ends in the lowest bin
searched, 1758 Hz = 568.9 us). Now:

- a periodic envelope is a line against its own neighbourhood (>= 60): the
  real skies read <= 25, the generator's chirp / pulsed jammers 170-450 at
  J/N -6..-4 dB
- the excess that names wideband noise or an in-band signal is the MEDIAN
  power of the window's 100 us blocks over the floor, not the mean; the floor
  is learned from that median too. Bursts
  don't move it; noise added to noise does. The real excesses were bursts:
  their kurtosis rose +0.12..+0.41 over the quiet floor's on the 8091
  capture (tap capture: median +0.31). A noise jammer's rise is
  -0.006..+0.005. Periodic pulses count from a kurtosis rise of 0.15 over
  the quiet floor's (or the old absolute 2.4)
- wideband noise / an in-band signal under +10 dB starts after 10
  evaluations in a row (2.5 s; a jammer is reported 2.5-3 s after it
  starts, 1 s before). The 20-minute tap capture's sky swelled over the
  -6 dB of "in-band signal" in runs of up to 6 evaluations (1.5 s, +1.4 dB),
  up to +4.5 dB for 2 (J/N +2.9 dB). With 3 evaluations it read "in-band
  signal, J/N -3.8..-5.3 dB" / "wideband noise, J/N -1.1 dB" eight times.
  The 8091 and 200 s tap captures ran 1-2 evaluations

**A gain change is no interference.** The plugin isn't told the tuner's
gain. A real installation switched from 38.6 dB to the tuner AGC (0.74 to
4.31 LSB rms, +15 dB band power) and read "wideband noise J/N +9.8 dB" for
330 s while the satellites' C/N0 stayed the same. Interference of J/N x
costs every satellite 10 log10(1 + 10^(x/10)) dB of C/N0; a gain change
costs none, because the sky and the noise are amplified alike. So when one
antenna's power step is about to be shown, the monitor compares the
tracked signals' C/N0 (3 or more) before the step with the C/N0 at least
1 s after it. If the loss falls more than 3 dB short of what that
interference would cost (capped at C/N0 - 25 dB-Hz, the lock limit), the
floor is learned anew and nothing is shown: "Band power up 15.7 dB, but
C/N0 down only 0.3 dB (median of 16 signals; interference that strong
would cost them 15.7): the receiver's gain changed - its noise floor
learned anew". A loss that fits, or satellites lost, shows it at once.
The C/N0 can only confirm a gain change, never prove one: a gain change
scales the input and leaves its shape alone, so the step must also keep
the shape the floor had before it - no periodic envelope line, the
spectrum as flat, the kurtosis (its median and its quietest window) and
the 100 us blocks' mean-over-median power within the floor's own scatter
of the 10 s before. If any of them moved, it is interference, whatever
the C/N0 says. A duty-cycled jammer costs the satellites unevenly: the
generator's pulsed jammer at J/N +10 dB on one antenna cost six signals
2-5 dB and one 24 dB, and their median called it the gain - it was
learned as "the receiver's gain changed" and never shown. Now it is
shown at 5 s, as before that check came in.
While neither is clear it is held for at most 2 s. A step that costs 3 dB
or less (J/N <= 0 dB) can't be told from a gain change that fast: it is
decided by the C/N0 loss averaged over 20 s instead (each signal's mean
over the 10 s before against its mean since, the median over 6 or more
signals). Less than half of what that much interference would cost means
the gain: the floor is learned anew with no event. Otherwise the kind is
shown, and at once when the latest loss already reads 1.5 dB or more.
Nothing is shown while it is undecided. On the clean 20-minute capture
that 10-60 s median change stayed within -0.8..+0.7 dB (16 signals; B1I
-0.4..+0.5 dB). With GLONASS's 3 satellites it swung -2.9..+2.8 dB, so
there is no decision with fewer than 6 signals. On the 200 s tap capture
the field's +1.6 dB step and +1 dB are learned (silently at 120 s, or at
103 s by the fast check), and noise raising the power +1.5 / +2 / +3 dB is
reported at 103 s as before. On the clean 20-minute capture the median C/N0 change over 1-3 s
stayed within -1.5..+2.6 dB (outside the calibration bursts). On the 200 s
tap capture, its second half scaled +3 / +6 / +10 / +15 dB (dithered,
re-quantized to 8 bits): every step was learned as a gain change, where
the build before read wideband noise / JAMMING for the rest of the run. A
noise jammer added there instead (+3 / +6 / +10 dB, a 1 dB/s ramp from -20
dB) was reported at 103 / 103 / 101 / 113 s, as before, and the capture's
calibration burst (+27..+31 dB, every satellite lost) after each gain step
still read JAMMING at once.

**More signal is neither.** The C/N0 check works both ways. A gain change
leaves the C/N0 where it was, except for what the receiver's own noise
(the tuner's, the ADC's) took from it: the roof Pi's switch from 38.6 to
44.5 dB raised the band +1.7 dB (over one floor) and every satellite's
C/N0 with it, +1.4 dB (13 of 14 up). That can't exceed the band's own step unless the
receiver was losing over 3 dB to its own noise before. A spoofer's copies
do just that: GNSS signals sum to ~-6.5 dB of the noise, so 17 copies 3
dB stronger than the sky raise the band +0.9 dB and every C/N0 +2.2..+2.7
dB, copies 10 dB stronger +4.5 dB and +5..+6 dB. So when the band's power
steps up (0.5 dB or more over its median of 3-12 s before; its absolute
power, so a floor learned anew moves no step) and the
satellites' C/N0 rises by 2 dB or more and at least as much as the band
(the median of 4 or more satellites over 25 dB-Hz, each over the last
second against the larger of its mean 3-6 s before and its median over
3-15 s before, so a level that dipped - a stall, lost samples, a
calibration burst - is no rise when it comes back), it is no gain change:
the floor is not learned anew - that would hide the spoofer's own power
from every later J/N - and its power shows as interference ("wideband
noise, J/N +2.6 dB"). The spoofing check takes it as a sign of weight 1:
"every satellite's level rose 5.1 dB, more than the band's power (+4.5
dB; 17 signals): a stronger copy of every signal - one transmitter?". It
holds while the band stays up; a gap in the input within its 15 s proves
nothing. The gain change's own text says "C/N0 up 1.2 dB" when the C/N0
went up, never a negative "down". Replayed over 74 page logs of the roof
Pis (34 000 s with 4+ satellites: cold starts, an hour's windows, starved
and dropping input, told gaps, calibration bursts, the governor's stages,
1-5 antennas, the live gain switches 38.6 / 44.5 / 49.6 dB / AGC), the
median rise with the band up 0.5 dB or more was +0.67 dB at most: the sign
never fired. On one antenna, the generator's takeover (every satellite
replaced at 45 s, the copies 0.3 chip off) now reads SPOOFING LIKELY: at
+3 dB at 47 s (the rise, every satellite at the same level, the levels
moving together), at +10 dB at 47-53 s; before, "suspicious" at most, and
at +10 dB "the receiver's gain changed".

**The antenna coming back is no interference either.** The floor follows a
lower power at once - by rule: a lower power is taken as the receiver's
own floor, an interference ending. So when the antenna's signal goes (its
LNA's power - the bias tee - off, a cable pulled), the floor silently
falls to the tuner's own noise and every satellite is lost. Judged by that
floor, the antenna coming back was interference: on the roof Pi, CH0's
bias tee off for 30 s (16 satellites before, none tracked from 3 s, the
band 8 dB down), then on - the band +8.1 dB, the satellites back at their
levels (median 43.5 dB-Hz, a fix 16 s later) and "interference: wideband
noise, J/N +6.9 dB" for 14 minutes, fading only as the floor crept up.
Now, on one antenna, a floor that fell 3 dB or more under the one the
satellites were tracked on, with none of them left, is no floor to judge
by: the step that follows is held and judged against the antenna as it
was - the satellites' levels in the 3 s before the fall and the band's
shape then. When 3 or more of those satellites
are tracked again with their median C/N0 less than 2 dB under their levels
before, and the shape is the antenna's (as for a gain change), the floor
is learned anew: "The antenna's signal came back: band power up 8.1 dB
with the satellites at their levels before (C/N0 down 0.4 dB, median of 3
signals) - its noise floor learned anew". A loss of 2 dB or more (what
noise at J/N -2.3 dB costs) or a moved shape shows it as interference. A
weaker antenna put in its place (C/N0 down 2 dB or more) is shown as
interference too. The levels before the fall are compared for 2 minutes
after it (the sky moves); fewer than 3 of those satellites back - the
receiver still searching after a long dropout - and the antenna is judged
as appearing (below). Noise rising while satellites are tracked is judged
as before.

**Nor is the antenna appearing.** Wideband noise added to the band can't
make satellites appear that weren't trackable before it. A new user starts
the decoder with the bias tee off (its default): the floor is learned on
the tuner's own noise, no satellite is found, the Fix row asks for an
active antenna on the bias tee - and switching it on read "Interference:
wideband noise" while the receiver went on to find 12 satellites. The same
after the antenna was gone for 30 s and the satellites came back later
than the step: the real 200 s capture with 30 s of receiver noise read
"wideband noise, J/N +1.1 dB" for its last 67 s. Now, on one antenna, a
step of the band's noise (wideband noise, an in-band signal) with no
satellite tracked in the 10 s before it - or after every satellite was lost
with the antenna and fewer than 3 of them are back at their levels - waits
for the searches, 60 s from the step at most (the roof Pi's cold start:
first satellites in 5-25 s, 8-10 in the fix by 40-60 s). Meanwhile the
Interference row says what is known and no more: "band power up 3.9 dB
with no satellite tracked before it: judged when the searches have had
their time (12 of 60 s)" - no Jamming text, nothing in the Spoofing check.
3 signals at 40 dB-Hz or more since the step: "The antenna's signal
appeared: band power up 3.9 dB with no satellite tracked before it, then 4
signals at 40 dB-Hz or more (noise can't bring satellites) - its noise
floor learned anew" ("came back ... after every satellite was lost" after a
dropout). None by then: shown as interference - which is what a noise
jammer switched on over a receiver that tracks nothing now costs: it is
reported 60 s later than before (a jammer while satellites are tracked,
pulses, sweeps and lines as before). Two guards: the step's shape (a line
in the envelope - pulses, a sweep - or a band that isn't flat: shown at
once; the kurtosis can't be compared, a real sky reads 2.6-3.4 against the
tuner's 2.0); and the signals' power - a step that is itself signal, a
spoofer's PRNs over a blind receiver, gives signals whose C/N0 add up to
the step: shown at once, never learned (the signals found so far, their
mean x at least 8, may make at most -3 dB of the step's power; an
antenna's satellites make -7 dB of an +8 dB step). A jammer that comes WITH
the antenna and still lets 3 satellites reach 40 dB-Hz is learned into the
floor with it: on the roof (third strongest satellite 44-48 dB-Hz) noise
up to J/N ~+3..+6 dB (the test harness: +1.2 and +5.3 learned, +9.1 shown
at 60 s).

The same step also starts the searches over. After a minute or more with
nothing tracked the receiver's searches were in their slow round - the deep
passes, every satellite held 20 s after each miss, the systems none of
whose satellites was found at a quarter of their share - and the Pi's
journey found 5 satellites by 12 s, 6 at 60 s, 9 at 120 s, where a cold
start the same hour tracked 10 at 3 s. That was the search's state, not the
interference verdict: on the real 200 s capture with the antenna off for
its first 60 s, the verdict removed but the searches left as they were
tracked the same 7 / 10 / 17 satellites 15 / 60 / 120 s after the antenna
came as with the verdict standing. Now a step up with nothing tracked
restarts them as at a cold start (the quick passes first, every system at
its whole share, no satellite held back): 15 / 17 / 16 tracked, 12 in the
fix at +60 s, the first fix 24 s after the antenna came - the capture from
its start: 14 / 17 / 17, 10 in the fix at 60 s, the first fix at 24 s.

On a KrakenSDR with one antenna (CH0) and four open tuners the step must
also reach the searches' tuner and the monitor. With nothing tracked the
tracking tries the tuners in turn, a deep pass on each; the Pi's journey
switched CH0's bias tee on while it sat on CH2, and the first satellite
came 90 s later (88 s for CH2's pass to end) instead of 6 s. And the
monitor read the five tuners as an array: an antenna appearing on one of
them is no coherent source, so no step was judged, and the array's floor
followed the +8.6 dB up within 60 s - neither line came. Now:
- every tuner's power is watched (the receiver's covariance, every
  0.25 s); a tuner 3 dB over the tracking one with nothing tracked takes
  the tracking at once, and the searches start over there;
- the round robin goes only among tuners within 3 dB of the strongest
  (an open tuner beside an antenna's is never worth a deep pass);
- with no array judged and nothing tracked for 10 s, the monitor reads
  the tracking tuner alone, as one antenna, so the step is judged as
  above. It does so until the array is judged and its wait has ended.
The floor is held while a step waits for the searches, so a jammer over
a blind receiver reads its whole step at the end of the wait.

The first J/N each jammer kind is reported at is unchanged on the
generator's scenes: noise / chirp / pulsed -4 dB, CW -12 dB, on one antenna
and on five. The pulsed jammer at -4 dB is now named "pulsed" (it was "in-band
signal"). On the roof Pi's 8091 capture (45 s, CH0 alone and the 5 tuners)
and its 200 s tap capture no event is left but the tap's calibration burst
(no CAL flag in a file). "Jamming"
combines it with the satellites: ⚠ JAMMED at J/N >= +10 dB, or C/N0 down >= 6
dB on every satellite when the interference explains that drop. "Every
satellite" means 4 or more tracked (the median drop of a clean GLONASS sky's
3 satellites reached 6.7 dB for 2 s on the roof Pi; of 4 or more it stayed
<= 5.0 dB on L1, 3.2 on B1I), and with no interference in the band the
"no; C/N0 down ..." remark waits until the drop has held 4 s. A CW /
narrowband line always explains it. Without a line, a J/N of x takes 10
log10(1 + 10^(x/10)) dB off every C/N0, and the drop may exceed that by at
most 6 dB. On the generator's jammer scenes the drop exceeded it by up to
+3.4 dB (pulsed, +5.7 dB J/N). On the roof Pi a collapse exceeded it by 36 dB:
"⚠ JAMMED: wideband noise, J/N +1.7 dB, C/N0 down 38.4 dB on every
satellite". There the host had dropped samples while the computer fell
behind, and every channel lost its code phase at each cut. Such a collapse
now reads "...; C/N0 down 38.4 dB on every satellite - more than this
interference explains", and with no interference at all it reads "no; C/N0
down X dB on every satellite with no interference in the band (the antenna
or its cable, or samples lost: the computer falling behind)". On the
generator's J/N sweep every jammer scene reads ⚠ JAMMED at the same J/N
as before. Events: "⚠ JAMMING in the GPS band: ..." (once per
interference, when its J/N first reaches +10 dB - a jammer switched on inside
an evaluation window is first seen weak, and the headline used to come only
with the first evaluation: 2 of 20 start offsets of the GLONASS CW scene had
none), else "Interference in the ...", "Interference now ...", "Interference
ended after N s".

**Per system** (where the band holds more than GPS C/A + SBAS; GPS + SBAS
alone keep the GPS receiver's texts):

- the verdict names the band's systems: "⚠ JAMMING in the GPS / Galileo /
  BeiDou B1C / QZSS / SBAS band" on L1 (the systems searched there), "BeiDou
  B1I band", "NavIC L5 band", and for GLONASS the window and its channels:
  "GLONASS window k -2..+1"
- a narrowband line in a GLONASS window is named by the FDMA channel it hits
  (its carrier within half the 562.5 kHz spacing): "CW on GLONASS k=+1" -
  the event, its talker and the spectrum plot's marker
- each system's C/N0 drop (the median of its satellites' fall from their best
  of the last minutes) is a fact, "C/N0 per system: down from their best of
  the last minutes: BeiDou B1C 16.9 dB (1), GPS 8.7 dB (5), Galileo 11.8 dB
  (4)" (satellites in brackets), and a system with 3 or more satellites
  tracked, 2 or more of them down >= 3 dB, its median >= 3 dB more than the
  least-hit system's (of those with 3+) while that one stays under 6 dB
  (`SYS_OTHER_MAX_DB`: a collapse on every system names none - the roof Pi
  starved read "C/N0 down most on GPS 35.0 dB (the others' up to 30.4 dB)"),
  is named in the verdict - a jammer on one system's spectrum
  (a narrowband one on the BOC(1,1) lobes of Galileo E1 / BeiDou B1C at +-1
  MHz, where GPS C/A has its first null; one on a GLONASS channel). A system
  with ONE satellite there is named only on spectral evidence: a monitor line
  (not a DME carrier's) inside that satellite's signal's main lobe - its power
  spectrum at the line >= half its peak (BPSK sinc^2, BOC(1,1) sinc^2 tan^2;
  `psd_rel` in spoof.cpp, self-test `spoof_psd`: at 1 MHz BOC(1,1) 0.81, C/A
  0.0005) - beside a system of 2+ to compare: "⚠ JAMMED: CW, J/N +20.0 dB,
  C/N0 down most on BeiDou B1C 16.9 dB, Galileo 11.8 dB (the others' up to
  8.7 dB)" (the lone B1C satellite was left out after F5 below: "down most on
  Galileo 11.8 dB"). It makes "⚠ JAMMED" only beside an interference the monitor
  measures: a line, or J/N >= 0 dB. Without an interference the Jamming row
  says nothing of it (the per-system fact keeps the numbers): "C/N0 down
  most on BeiDou B1C 6-9 dB ... (a jammer on that system's spectrum?)" came
  on the roof Pi's clean sky with 1-2 B1C satellites tracked, and next to the
  old monitor's sub-noise "swept (chirp)" it read "⚠ JAMMED". On the
  20-minute tap capture the median drop of B1C's 2 satellites reached 5.5 dB
  (one low satellite fading; named 7 s); with 3 or more satellites a
  system's median stayed <= 4.0 dB (Galileo 3, GPS 5-10, SBAS 3). Never
  after lost samples, and never from one satellite's or a pair's fade (a lone SBAS GEO, NavIC L1 or B1C satellite
  with no line on its spectrum), nor under **wideband noise**: it covers every
  system - the BOC signals just lose a little more of it (+15 dB noise read
  "down most on BeiDou B1C 4.6 dB" before)

**Anti-jam** (option `anti_jam`, on): narrowband lines (J/N > -8 dB,
narrower than 30 kHz) are **notched out of every antenna with the same
filter** (a complex single-pole notch per line, ~15 kHz wide) - the
satellites' phases across the array stay as they were, and it works with one
antenna too; interference above the noise after that (J/N > +3 dB for 1 s)
turns on **power inversion** for the tracking stream (the array's nulls on
it: w = R⁻¹e₀, antenna 0's gain kept; off again under -3 dB for 2 s). On the
test scenes every satellite stayed tracked under a +20-25 dB jammer. Power
inversion needs two receiving tuners, CH0 among them (*Which tuners
receive*): with one antenna and open tuners it stays off.

The noise source: heimdall's calibration bursts (and the moments after a
retune) are broadband noise, not the antennas - kraken_doa tells the plugins
(`kp::Host::calibrating()`, wire CAL): the monitor skips them and the
tracking loops coast through them (code and carrier carried on, no lock
lost, no bits).

## Spoofing checks

`spoof.cpp`, once a second. Each finding has a weight; the verdict is "no
signs of spoofing" (0), "suspicious" (1-2), "⚠ SPOOFING LIKELY" (3+). A
finding stays 15 s after it was last seen; its event says what was found.
Every system's satellites take part in the generic checks (keyed by
satellite); the modules add their own findings (`NavCtx::hints`).

| check | weight | how |
|---|---|---|
| **one direction** | 3-4 | each satellite's spatial signature u (main eigenvector of its de-spread covariance, ~30 s): a terrestrial spoofer sends every PRN from one antenna, so its PRNs share one u - \|u_i^H u_j\|² >= 0.9 for 3 satellites whose ephemeris directions are >= 25° apart (4 when the sky isn't known yet; SBAS GEOs with their MT9 / MT17 directions). **Needs neither the array's geometry nor its calibration**: a per-antenna phase / gain error multiplies every u alike and cancels. Satellites whose signature a jammer's leak would dominate are left out, and so are satellites first tracked (or found by the audit) while a jammer of J/N >= +6 dB was on, until their data decodes (`SatInfo::jam_acq`: a spoofer's PRNs carry data, a jammer's false acquisitions don't - a pulsed jammer with anti-jam off came out as G16, S128, S130, S149, J05 ... "from ONE direction", SPOOFING LIKELY at 45-58 s; nothing now). Members whose orbits put them within 25° of each other count as one direction (co-located geostationary satellites - Tokyo's QZS-3 / MSAS and NVS-01, 3° apart - are no group of their own; each member without a known direction counts as one). A fix of several systems leaves the one-direction satellites out when the others still give a fix. Satellites found with no slot to track them take part with their acquisition's signature (the audit, below: 0.97 alike while no orbit gives their direction) |
| two signals of one PRN | 2-3 | (not of a satellite tracked since a jammer came on and decoding nothing yet: both "signals" can be the jammer's) now and then a search of a tracked PRN with its code phase masked out (+-4 samples, +-1.5 kHz; GLONASS every other time its channel's whole Doppler range): another peak within 18 dB (its own correlation sidelobes are -24 dB) that is no cross-correlation of the far stronger PRNs, found again by the search right after = the genuine and a counterfeit signal at once - below. A fix of several systems leaves out a system two or more of whose satellites show one, when the others still give a fix |
| position | 3 | the fix more than the "Position check" option (300 m) or 6 x HDOP x the range budget, whichever is more, from the station's location (Station Information) for 3 s. The range budget is 5 m for the CDMA systems (30 HDOP-metres: L1 / B1I as sharp as before) and 50 m with a GLONASS satellite in the fix - its FDMA channels pass the front end with a code bias of their own (the roof Pi, one clock at the true position: k +1 +38..+72 m, k 0 -29..+4, k -1 -39..-10, k -2 -30..-7 m; another day, other satellites: k +1 / 0 / -2 +44 / -1 / -44 m; the synthetic four-channel sky lands 2 m from its station, so not the decoder): a GLONASS fix is judged beyond 300 m per HDOP (900 m at HDOP 3). A fix beyond HDOP 10 judges nothing about where it is - no position sign and no distance on the Spoofing row: the Pi's 4-satellite GLONASS-only fix (no redundancy: residuals 0.0 m, no RAIM) at HDOP 18-45 sat 650 m - 2.4 km from the station and read "SPOOFING LIKELY: the fix is 1704 m from the station's location" for 225 s. A 4-satellite fix at good geometry is still judged: a spoofed position 3 km off at HDOP 2.5 is caught |
| below the horizon | 3 | a satellite received at > 30 dB-Hz although its ephemeris - healthy and inside its fit interval - puts it under -5° elevation (a stale or unhealthy ephemeris is no evidence: real B1I's C58 sent a 21.7 h old one with SatH1 = 1 and came out at -43°, SPOOFING LIKELY) |
| Doppler | 1-2 | Doppler residuals > 25 Hz after the velocity + clock-drift fit |
| RAIM / residuals | 1-2 | a satellite left out by RAIM; pseudorange residuals > 60 m rms. Neither counts a satellite re-converging in the 3 s after a coast through a gap or a calibration burst the host told of (the fix still leaves it out). Nor a tracking fault of a BOC signal (Galileo E1, BeiDou B1C, L1C): a channel locked on a side peak of its own signal ranges the side peak's distance off (146.5 m; the fix absorbs part of it), and the tracker's side-peak guard takes it off - at ~30 dB-Hz seconds later. So a BOC satellite left out by up to its side peak + 30 m, tracked under 60 s or under 35 dB-Hz, raises no sign while the guard is at work: for 5 s from the outlier or from the guard's last jump off a side peak, whichever is later. Taken off -> its details say so ("Side peak"), no spoofing sign; still out once the guard has proven its main peak since that jump and since this run of left-out fixes began, or 5 s with no jump -> the sign as before; lost before -> nothing. An established satellite over 35 dB-Hz pulled off is signed at once. On the roof the Spoofing row read "suspicious: ... (RAIM): E28 (+126 m)" for 15 s after E28, acquired 11 s before at 31 dB-Hz, was out of one fix and taken off a side peak within 2 s (and E32 +74 m / +75 m twice in an hour, E29 +56..+68 m in another); on the Pi E06, acquired 28 s before at ~30 dB-Hz, was out at +60 / +91 / +69 m in 4 s and taken off a side peak three times in 8 s: 19 frames "suspicious". The RAIM finding alone also ends when its satellite is gone, or back in the fix with a residual under 30 m for 3 s - not 15 s after its last outlier (with another finding it keeps its hold, so findings seconds apart still add up) |
| transmit time / clock jumps | 2 | a tracked satellite's time of week not where its own clock says; GPS time between fixes not advancing with the sample clock (> 50 us); the oscillator drift jumping > 0.05 ppm/s. Jumps of whole seconds are one finding ("replay": a replayed / meaconing signal, or a recording looping). Only across a satellite tracked all the while. A satellite's jump (LNAV: GPS, QZSS) counts once the next subframe follows the new time, and only from a time two subframes had agreed on; a frame sync needs the HOW's subframe ID to follow from its TOW and both t-bit pairs 00 (a data word starting with the preamble, 7 words before QZSS J04's real TLM, gave "transmit time jumped -259444 s" - a replay finding on a genuine satellite). (Satellites whose transmit times are > 0.1 s from the others' - they kept a time from before such a jump - are left out of the fix until their next subframe; the group confirmed by a subframe most recently stays). A replay moves every satellite of its system alike: whole seconds are the replay finding only when two or more satellites of one system jumped by the same step (within 2 ms). One satellite alone, or two by different steps, is weight 1: "transmit time jumped C30 -1782.0 s, no other satellite of its system by that step - its frame misread, or one signal faked". In the same way, a system's time > 0.1 s off the others' counts (weight 2) only when two or more of its satellites are off alike (within 0.1 s: their ranges differ by up to ~55 ms). A satellite off on its own is left out until its next frames, its time dropped, with no finding: "C30: transmit time ... off GPS's, no other satellite of its system with it" |
| PC clock | 2 | GPS time vs this computer's clock > 2 s (option `pc_clock`; off for recordings). GPS AHEAD of the PC always counts; GPS BEHIND it only beyond the decoder's own lateness - the wall clock minus its input's position, over the least of the last hour (the input waits in the pipe and kraken_doa's queues while the machine is busy; the row then says "this decoder 2.5 s behind its input"). The lateness starts anew with a retune. Only a fix whose time moves on with the samples counts: one that stands still says nothing about GPS time |
| C/N0 | 1 | 3+ satellites above 53 dB-Hz; 6+ satellites within 0.8 dB of each other |
| more signal | 1 | the band's power stepped up (>= 0.5 dB) and every satellite's C/N0 rose with it, by 2 dB or more and at least as much as the band (the median of 4+ satellites; *More signal is neither* under *Jamming detection*): a stronger copy of every signal. Held while the band stays up; not across a gap in the input |
| levels together | 1 | the satellites' C/N0 rising and falling together (r > 0.7 over 40 s, detrended, clipped to +-3 dB), only over the seconds every one of them was tracked steadily - 5 s after its acquisition, not the last 6 s before a loss - and not within -4..+8 s of a second where most satellites were lost or 3 dB down at once (a gap of the whole signal - a looping recording, a blockage - drops every level together: the C/N0-drop check reports that; it made the clean looped open sky of the debug playback "SPOOFING LIKELY"), nor of a second the monitor saw interference (a jammer's noise moves every level together too: it fired after every jamming scene, and on real B1I after an 8 s in-band signal, r 0.75). And only what the band's noise doesn't explain counts: C/N0 is signal over noise, so a noise moves every level together as surely as one path does - on one antenna the roof's band power wanders by 1-2 dB for minutes (the front end, weak emitters too faint to be named) and every satellite's C/N0 follows it (-0.8 dB per dB over a logged hour, r -0.88): r 0.70-0.86 for 16 % of that hour. Each level is fitted on the band's power over the receiver's floor (the "Noise floor" row; slope 0 to -4, only while that power moves > 0.2 dB rms over the 40 s) and that part taken out - never raising r. Replayed over the roof's logged hours (one antenna, ~25 h): 0 % of the seconds left over 0.7 (the most 0.46). A spoofer's levels stay evidence: one whose own power raises the band with them is never taken out (the slope is never positive), and the noise out never raises r |
| ephemeris | 2 | an ephemeris changed without a new issue of data (like with like: *One satellite, two messages*) |
| in-band signal | 1 | a weak coherent source in the band (coherent J/N <= +3 dB) while 4+ satellites are tracked - measured on the antennas judged now (back in coherent mode from independent, the first frames read the last single tuner's evaluation: "J/N -99.0 dB", a value never measured; and the array counted as known with all five tuners, so the direction checks ran there - neither any more) |
| channel vs almanac (GLONASS) | 2 | a satellite on an FDMA channel its almanac (strings 6-15, with its k) gives another: "R03 on channel k +0, its almanac gives it k +5" |
| ephemeris time (GLONASS) | 1 per satellite | the frame's time (string 1's tk) outside its ephemeris' tb interval (+-15 min, longer by P1): "R01: frame time 03:00:00 is -135 min from its ephemeris' tb 05:15:00" - data from another time |
| Hamming (GLONASS) | 1 | 6+ of a satellite's last 20 strings failing the Hamming check where noise can't fail them: a string counts as failed only at an Eb/N0 of its own soft bits of 7 dB or more (C/N0 ~24 dB-Hz: Eb/N0 is the C/N0 - 17 dB for the 20 ms relative bit; on the plugin's generator noise fails 5.8 % of strings at 7 dB, 1.8 % at 8, 0.4 % at 9, and at most 2.6 % of all strings fail AND read 7 dB or more - 6 of 20 that way about once in 10^5 strings), and strings the receiver erased (lock lost, a fade) not at all - a transmitter coding strings wrongly. On the roof Pi's G1 band round three weak satellites fading in and out (20-29 dB-Hz while they failed) read "R16: 6..11 of its last 20 strings failed" for 25 s and R24's for 35 s |
| L1C vs LNAV (GPS III, QZSS) | 3 | a satellite's L1C (CNAV-2) orbit more than 100 m from its C/A's LNAV: "one of the two signals is not the satellite's" |
| QZSS alert | - | the alert flag (HOW bit 18) takes the satellite out of the fix (UNHEALTHY), not a finding |
| B1C data / pilot (BeiDou) | 2 | `b1c_quad`: the data's absolute sign (known once the secondary code is synced) the wrong way round in two frames in a row |
| GEO direction (SBAS) | 2-3 | the array's geometry fitted on the ranging satellites' signatures at their orbits' directions (>= 6 above 10 deg, used only when the fit holds on every antenna); a GEO whose signature is under 0.5 of the one the fit predicts from its MT9 / MT17 direction, its best fit 20 deg+ away, for 10 s: "S124 (from az 60°, its orbit's az 5° ...) - 60°+ from where its orbit puts it" (two GEOs or more: a strong sign). Catches a spoofer of the GEOs only where they sit too close together for the one-direction test (New Zealand's S124 / S139 / S141, 8-20 deg apart). The same for a satellite found with no slot whose orbit an ephemeris / almanac gives (the audit, below) |
| GEO Doppler (SBAS) | 2 | a GEO's Doppler off its orbit's (MT9 / MT17) prediction at the station: 150 Hz against a ranging-grade MT9 (URA < 15); against an MT9 not for ranging or an almanac, 250 Hz + what a GEO inclined up to 15 deg can add (~670 Hz from 37 S, ~270 Hz near the equator) |
| SBAS messages | 1-2 | an MT9 and another GEO's MT17 of it more than 200 km apart (DO-229's coherency test), an MT9 that is no geostationary orbit, a preamble cycle that breaks or doesn't fit GPS time, messages failing their CRC on a clean signal (10 of the last 20 that came at Es/N0 > 6 dB - each message's own Es/N0: under a jammer S122 decoded 0 of 60 and 29 of 30 after it, and the jammed ones were judged against the Es/N0 after, SPOOFING LIKELY on real data -, or none in 30 s); a GEO far (> 10 deg) from its PRN's 2026 allocation is an event, not a finding |
| NavIC | 1-2 | subframes out of the SF1-SF4 order (not from a satellite that never sent SF1 / SF2 - messages only - nor with its Alert flag set: real I05 / I07 sent nothing but CRC-valid SF4s with Alert set in 2025), a NavIC - GPS offset far from a few ns |
| OSNMA (Galileo) | 1-3 | a failed tag, TESLA key / MACSEQ, keys that disagree, a DSM-KROOT failing verification (3, held 45 / 90 s; a failed DSM still broadcast found again; a tag / MACSEQ failure in a MACK whose Tag0 verified NMAS = Don't use: a note); a DSM-PKR whose Merkle proof matches none of the roots is a FACT, not a finding ("a Merkle tree not in osnma_root (renewed?): nothing can be authenticated" - a forged one can't pass the proof either; genuine December 2023 data under the tree before 2024-01-15 gave SPOOFING LIKELY for 4 days); OSNMA absent - received before and on no satellite for 5 sub-frames (1 for the first 10 min, then 2: the Galmon logs had 60-90 s without it seven times), or a chain in force, its keys verified all along or its fields withheld on received pages (>= half the satellite sub-frames of 5 min), and nothing authenticated for 5 / 12 min (2) - *Galileo E1* |
| system time vs broadcast | 1-2 | (L1, several systems) each clock group's offset to the fix's reference group - the inter-system bias, or by a system's own fix when it is out of the combined one - more than 300 ns from the offset the systems broadcast, 10 fixes in a row: Galileo GGTO (I/NAV word 10), BeiDou BDT - GPST (B-CNAV1 BGTO / D1 A0GPS), NavIC - GPS (MT26 / MT17); QZSS runs on GPS time: its satellites' mean residual at the fix against the GPS satellites' (from 1 us on QZSS also leaves the fix after 3 fixes - it shares GPS's clock) - not while GPS itself is suspect (GPS's own fix far from the station, or flagged): then QZSS agreeing at the station names GPS instead ("GPS time +1417 ns off QZSS time ... while QZSS's satellites agree at the station's location and GPS's own position doesn't", weight 1; a GPS spoofer had genuine QZSS "-1110 ns off GPS" and left out before). Weight 2 from 1 us on ("BeiDou - GPS time -3905 ns off the broadcast BeiDou - GPS offset (BGTO / A0GPS)") |
| system time step | 2 | a clock group's offset stepping (its last 3 fixes all > max(150 ns, 8 MAD, 5 x the two levels' standard errors combined) from the median of the 10-30 before, together - only between estimates of comparable quality: each offset's error from the solution's covariance (5 m or the residual rms, x its DOP), the new fixes' at most 2x the level's, the level made of fixes as good as the new ones; a remark from fixes worse than its level ends when the offset is back there on as good fixes): "BeiDou - GPS time stepped -3903 ns at 87 s while the other systems' stayed" - one system's signals taken over; every other group stepping alike = the reference's ("GPS's time stepped ..."). Held 2 min; the history starts over when the reference's clock group changes (a system leaving it moves that clock) |
| system position | 3 | (L1, several systems) each system with >= 4 satellites solved alone, 2-3 by their own clock at the station's location (or where two other systems agree): its fix more than the Position check (300 m, 30 HDOP-metres) from the station - without it, from two other systems that agree -, or its ranges' spread beyond it, 3 s in a row (an own fix before the first combined one: at once): "Galileo's own fix (4 satellites) is 3.0 km from the station's location - its signals are not the satellites' (left out of the fix)". The system leaves the fix while the others still give one - else the text says it can't be ("(it can't be left out of the fix: too few satellites of the other systems)"); every system far = the fix's own position check (none singled out); two systems apart without the station: weight 2, which one isn't known. The station's height (Station Information has none): the median of the last good fixes' heights (within the position check of the station, residuals <= 30 m rms, no system flagged - a spoofed compromise fix's 2358 m made genuine QZSS's ranges "disagree by 376 m" before); none yet: a 2-3 satellite system's own height is fitted within -500..9000 m |
| ranges at the station (no fix) | 2 | too few satellites for a fix (a GLONASS window, NavIC L5 with 3, 2 GPS + 2 Galileo), the station's location known: each clock group's clock from its satellites there and ONE height for all of them - the good fixes' (above), else fitted within -500..9000 m -, a satellite's residual beyond 300 m 3 s in a row: "R09's range 1827 m short against the other GLONASS satellites' at the station's location"; 2 satellites: only what no height in that range explains ("E03 and E07: their ranges disagree by 2.4 km at the station's location (Galileo's own clock, at any height from -500 to 9000 m ...)"). It used to take 0 m and only double the limit: clean 2-satellite GLONASS / NavIC skies at 3600 / 4300 m read "disagree by 2.9 / 3.4 km". The fact "Time (station's position)" gives the time, the residuals and the oscillator (from the Dopplers, the station standing still); the groups' offsets go to the two checks above |
| time jump at the station (no fix) | 2 | each satellite's own receive-time estimate there against its last one (<= 30 s back), the median over the satellites in both, against the sample clock (the oscillator's drift; 1 us + 5 ns x the gap's seconds squared), the next second confirming it: "GLONASS time jumped -3906 ns between seconds (at the station's location, no fix)"; whole seconds = replayed / looping. (The whole solution's time compared across a change of the satellites or of the fitted height moved by their residuals: "NavIC time jumped -3464 ns" at 4300 m, SPOOFING LIKELY with the above) |
| one satellite, two signals | 2 | a satellite tracked on its C/A and its L1C (GPS III, QZSS) or L1S (QZSS): code phase (C/A vs L1C, mod 1 ms: the same satellite clock - within 5 ns on the test scenes; limit 300 ns), Doppler (10 Hz, once the second signal's secondary code is found - that proves its carrier: on the Pi an L1C pilot false-locked 50 Hz off read "Doppler -50 Hz apart" for 5 s until the receiver moved it; settled, the 20-minute roof tap's 931 C/A-L1C pairs stayed within 0.13 Hz), the second signal's own spatial signature against the first's (\|u1^H u2\|² < 0.5), 5 s in a row: "J03: its L1C and its C/A are not one transmitter's (code +10.01 us apart)" - a spoofer of one signal |
| L1C missing | 1 | a satellite that sends L1C (every QZSS one; a GPS PRN whose L1C was tracked this session) without an L1C channel for 90 s while its C/A is >= 40 dB-Hz, slots are free and L1C comes from others: "J02: no L1C though its C/A is at 49 dB-Hz ... (a simulator's C/A alone?)" |
| BeiDou - GPS offset | 1 | a broadcast BDT - GPST over 1 us (normally tens of ns; B1I's A0GPS can be checked only so - B1I is alone in its band) |

**Two signals of one PRN** (the core, every system): a second signal counts
only as a peak (its best > 1.15 x its best elsewhere, as a pass's hit, and
its Doppler row not lifted as a whole: a narrowband line in the band - a CW,
notched or not yet, a sweep, pulses - correlates with the code at every code
phase alike, 1.00-1.06; a copy of the code 1.3-17) beside the tracked signal
still in the same block (within 4 dB of its C/N0 - 8 dB for a BOC code, whose
narrow peak loses more on the search's sample grid -, >= 30 dB-Hz): at a
recording's loop seam the search found the restarted copy while the tracked
channel followed a signal no longer there (the mask read 25-29 dB-Hz,
noise). A finding just before its satellite was lost, or around a gap of the
whole signal, is void too (a block that straddled the seam). Cross-
correlations ruled out: C/A family - a peak on a 1 kHz line of a 15 dB
stronger satellite, or of an SBAS GEO 6 dB stronger (the GEOs share one
Doppler, the oscillator's: their leakage adds up in a GPS satellite's
search); other codes - the strong satellites' predicted cross-correlations
summed, the partial correlations of their sign flips included. Beside other
systems' lists (every signal; GPS + SBAS alone keep the one search) it must
be found again by the search right after, where the first one found it: the
satellites' summed cross-correlations give one-off peaks just over the
threshold (NavIC's GEO / IGSO; GPS beside the other systems: the real ION
recording's G21 at +480.8 chips, Tokyo's G03 at +263.1 chips - both gone). A
spoofer's copy is flagged one search (~2.5 s) later.

A system two or more of whose satellites show a second signal (which of the
two a channel holds isn't known, and the copies pull it) leaves a fix of
several systems when the others still give one: a GPS-only spoofer at +6 dB
beside the genuine signals kept every GPS satellite in the fix before
(residuals 13 m rms, the height 65 m off, BeiDou - GPS -68 ns); now "GPS left
out of the fix: two signals of several of its PRNs" and the fix is BeiDou's,
QZSS's and NavIC's (6 satellites there - HDOP 9.7, 26 m).

**Satellites with no slot (the audit, `receiver.cpp`, with an array beside
other systems' lists):** at `cpu` Normal a rich L1 sky fills the 12 slots
before B1C gets one, at Low (8) Galileo gets none - such a system's spoofer
went unseen (harmless to the fix, which doesn't use them, but unseen). A
satellite a list's pass can't give a slot is now searched anyway - in a list
with fewer than 4 of its satellites tracked (with more, the tracked ones
carry the checks, and its PRNs not in view would be searched for nothing at
every pass: the clean 10-min loop at `cpu` High took 22 s of searches, 7
before) -, at half pass 0's integration (a spoofer outshines the satellites
it replaces; the sweep over a system's PRNs twice as fast), its list's credit
at its share - the cold start's 6x for the first such pass, 1x after. Found, it gets no slot
(a hit that a slot fits by then starts its channel as a pass's would): its
per-antenna correlations at the found code phase (refined +-0.3 sample on the
tracking stream - a BOC peak loses ~2 dB a quarter sample off) and Doppler
over the ~100 ms still in the antennas' rings, in pieces of <= 2 ms (no sign
flips inside a code period), whitened like a tracked satellite's capture ->
its spatial signature (`AcqSig` -> `Spoof::add_signature_acq`). It is then
found again within 150 Hz of its carrier (8 ms of signal, cheap) every 2 s
for its first 3 finds, every 5 s after, instead of in the passes, and
forgotten after 3 misses. In the one-direction
test such a satellite counts with a signature up to 20 s old; without an orbit
for its direction (no ephemeris / almanac: B1C beside L1 has none) it must be
alike to 0.97 instead of 0.9 - it stays without a direction for good, unlike a
tracked satellite before its ephemeris, and four satellites within ~12 deg of
each other (0.9 on the 0.08 m test array) happen in a rich sky now and then,
within ~6 deg (0.97) hardly; one transmitter's PRNs read 0.99-1.00. With an
orbit (an almanac of a tracked satellite of its system) it is also judged like
an SBAS GEO against the fitted array ("found by the search, no slot to track;
... from elsewhere than its orbit puts it", weight 2, 3 for two or more). The
group's finding names them: "C23, C25, C32, C37 arrive from ONE direction
(spatial signatures 1.00 alike) (C23, C25, C32, C37: found by the search, no
slot to track) - a transmitter on the ground". Verification (Tokyo L1 sky of
the matrix, 75 s, 5 antennas): the B1C spoofer at `cpu` Normal - its 4 PRNs
found 40-56 s in, LIKELY at 61 s (nothing before; High: 29 s as before); the
Galileo spoofer at Low - found 6-46 s, LIKELY at 54 s (nothing before); the
QZSS spoofer (QZSS has slots at every setting) as before: LIKELY 39 / 33 / 21
s at Low / Normal / High; the clean sky at Low / Normal / High and its 10-min
loop: no finding (genuine B1C / Galileo PRNs found by the audit from their
own directions). CPU of the clean 10-min loop (desktop core, 5 antennas):
Low 8.4 -> 9.4 %, Normal 11.2 -> 12.2 %, High 13.8 -> 13.9 % (the starved
lists' shares, which they spent on nothing before). A cold start costs more
(the adversarial verification: the 90 s clean sky, quiet machine, repeated):
Low 8.5 -> 10.7 % (+26 %; acquisition 0.76 -> 2.74 s), Normal 12.4 -> 14.2 %,
High 16.3 -> 16.5 %; over the loop's first minutes ~+2 points - on a
Raspberry Pi 5 core (3-4x slower) ~6-8 points: turn the systems off that
aren't in view (`bds`, `gal` ...) where that matters. Not caught by the
audit: a spoofer at the genuine signals' own power - the audit takes one copy
per PRN (the stronger peak, at random then) and runs no second-signal search
for its satellites: with `--spoof-db 0` the B1C spoofer at Normal and the
Galileo one at Low gave nothing within 75 s (as before the audit); and the B1C
spoofer at Low comes late: one direction at 97 s (a 180 s scene). A spoofer of PRNs the audit
hasn't found before (none of them in view genuinely) waits for the next blind
sweep at 1x: B1C ~6 min at Normal; one that copies satellites the audit
already holds is seen within seconds (the 2-s searches find its stronger
copy). Without an array (one antenna) nothing changes: the audit needs the
signature. A satellite has no talker from its audit (no DoA in the 📡 DF list).

Satellites at high elevation have little azimuth on a horizontal array (their
phases across it shrink with cos el): their bearings mean little; the
signature test leaves pairs close in the sky out by their ephemeris.

**Gaps in the input** explain only what they can. Samples lost and TOLD by
the host are counted by the receiver's clock, so nothing compared across
time needs a pause: void is only evidence that straddles the cut - a fix in
the 2 s after it (the coasting loops settle), and a bit-stream statistic
whose span holds it (an SBAS CRC rate over its last 20 messages, a preamble
cycle, GLONASS Hamming rates, NavIC subframe order, OSNMA pages, levels
together). An SBAS satellite's time is no longer compared with a GPS time
taken before a told gap (Host time doesn't count the lost samples: it read
"its time jumped -3 s against GPS time"). A gap the receiver INFERS (three
or more satellites lost at once, the count unknown) can only make the
sample clock lag the signals: their time may then step AHEAD by one amount
common to every satellite and system, once, as each channel decodes its
time again (GPS 6 s, GLONASS 2 s, BeiDou 18 s, Galileo 30 s). That step is
allowed, and a fix's evidence is void while a channel that coasted through
the gap hasn't re-anchored - its time jumped, or it decoded its time again -
(32 s at most; the systems' offsets per system); such a channel is out of
the fix meanwhile.
A takeover that loses every satellite leaves no channel to settle, so its
fixes count at once. Always findings: any step of the time BACK, forward
steps that differ, the systems' offsets moving, GPS time ahead of this PC,
and what is measured at one instant (one direction, below the horizon,
levels, the GEOs' and the audit's directions). A C/N0 collapse after a gap
is no jamming ("no; C/N0 down X dB on every satellite after samples were
lost", 15 s). While a gap's straddle window is open the Spoofing row says
"checks across the cut paused: samples lost 3 s ago (2 gaps, 1 told by the
host)". Samples lost with no word and no satellite lost (a block lost before the
plugin - USB, the CPU) read as a forward step of every signal's time alike:
the first channels whose time jumps ahead by one step - SBAS within a
second, GPS within 6 s - make it such a gap of its own, anchored on that
step; the receiver clock's step between fixes and the time at the station
confirm it. It carries no weight; the "Input" row counts it: "3 steps of
lost samples upstream in the last hour (80.00 ms in all; the last +20.00 ms
= 48000 samples, 47 s ago)". A channel that coasted through a gap or such a
step is out of the fix until it decodes its time again, and a BeiDou B1C /
B1I channel whose frame doesn't fit its running time without a clean SOH /
header no longer keeps that (predicted) time in the fix: it is out until a
frame fits again or the next says the same step. GLONASS strings count in
the Hamming statistic only once a time mark confirmed their alignment. A
time jump counts only once it is 2 s old: the jumps decoded right after a
cut can come before the receiver has lost enough satellites to infer the
gap.
Measured on the real tap captures with untold cuts of 20 / 40 ms (L1, B1I,
G1): before, L1 read "⚠ SPOOFING LIKELY" ("Galileo - GPS +20 ms", time
jumps), B1I "transmit time jumped C01 / C03 / C04 +0.020 s" and G1 "SPOOFING
LIKELY" (GLONASS -0.020 s, Hamming); now none of them flags anything, and
the Input row counts 3 / 2 / 2 lost steps. Told and untold cuts of 5 ms to
4 s (single ones and 10-20 a second for a minute, on the 200 s and
20-minute L1 taps and the 5-tuner capture) raise no verdict and no event.
A spoofer that takes over after an outage of 0, 1 or 3 s, with its time
stepped -2 s .. +2 s (24 generated one-antenna scenes), is still flagged
SPOOFING LIKELY in the same second as before: 10-16 s after the takeover,
or 4-14 s with the PC clock. One system spoofed after a 3 s jammer is
flagged at 14 s, or 9 s with the PC clock.
Self-test `spoof_gaps`: random gaps, findings and time steps against the
rule.

### Every check, every system

What can be compared depends on the band: L1 holds GPS, Galileo, BeiDou B1C,
QZSS, SBAS (and NavIC L1) in one fix; BeiDou B1I, GLONASS (a window of four
FDMA channels) and NavIC L5 are each alone in theirs. The checks across
systems and signals (`xsys.cpp`) run where the band holds more than GPS C/A +
SBAS; with those two alone (the other systems off) the GPS receiver's checks
are as they were. Y = applies; a = needs the array (2+ antennas); s = needs
the station's location; L1 = only beside other systems (L1); - = no.

| Check | GPS | Galileo | B1C | B1I | GLONASS | QZSS | SBAS | NavIC L5 |
|---|---|---|---|---|---|---|---|---|
| *Spoofing* | | | | | | | | |
| one direction for several PRNs | a | a | a | a | a | a | a | a |
| a GEO from elsewhere than its MT9 / MT17 orbit | - | - | - | - | - | - | a | - |
| a GEO's Doppler vs its orbit | - | - | - | - | - | - | Y | - |
| a second signal of a tracked PRN | Y | Y | Y | Y | Y | Y | - | Y |
| one satellite's two signals agree (code, Doppler, direction) | Y (C/A + L1C) | - (E1-B / E1-C: one channel) | - (B1C / B1I: never at once) | - | - | Y (C/A + L1C; + L1S: Doppler, direction) | - | - |
| L1C missing on a satellite that sends it | Y (its L1C seen before) | - | - | - | - | Y | - | - |
| the fix vs the station's location | s | s | s | s | s | s | - | s |
| each system's own position vs the station / the others | L1 | L1 | L1 | - (alone) | - (alone) | L1 | - | - (alone) |
| ranges at the station's location, too few for a fix | s | s | s | s | s | s | - | s |
| received though below the horizon | Y | Y | Y | Y | Y | Y | Y | Y |
| Doppler / pseudorange residuals (RAIM) | Y | Y | Y | Y | Y | Y | - | Y |
| transmit-time jumps, replay (whole seconds) | Y | Y | Y | Y | Y | Y | Y | Y |
| receiver clock / drift jumps between fixes | Y | Y | Y | Y | Y | Y | - | Y |
| the time at the station jumping (no fix) | s | s | s | s | s | s | - | s |
| one system's time > 0.1 s off the others' | L1 | L1 | L1 | - | - | L1 (GPS group) | - | - |
| its time vs the broadcast offset to GPS | (the reference) | L1 (GGTO) | L1 (BGTO) | size of A0GPS only | - (tau_GPS: no GPS in its band) | L1 (= GPS time) | - | size of MT26 only (L1 with NVS-01: MT17) |
| its time stepping against the others' | L1 | L1 | L1 | - | - | L1 (residuals) | - | - |
| GPS time vs the PC clock | Y | Y | Y | Y | Y | Y | - | Y |
| navigation-message authentication | - | OSNMA | - | - | - | - | - | - |
| ephemeris changed without a new issue of data | Y | Y | Y | Y | Y | Y | - | Y |
| the modules' own checks | L1C CNAV-2 vs LNAV | OSNMA failures / absent | data / pilot phase | - | Hamming, tb, FDMA channel vs almanac | health vs signal; L1C CNAV-2 vs LNAV | CRC, preamble cycle, MT9, coherence | subframe order |
| C/N0 strong / uniform; levels together | Y | Y | Y | Y | Y | Y | (levels) | Y |
| a weak coherent in-band source | a | a | a | a | a | a | a | a |
| left out of the fix: one-direction PRNs, 2+ second-signal PRNs, its own position / time off | L1 | L1 | L1 | - | - | L1 | - | - |
| *Jamming* | | | | | | | | |
| power, coherent J/N, lines, sweeps, pulses, noise, saturation | Y | Y | Y | Y | Y | Y | Y | Y |
| the verdict names the band's systems | L1 ("GPS band" alone) | L1 | L1 | "BeiDou B1I band" | "GLONASS window k a..b" | L1 | L1 | "NavIC L5 band" |
| a CW named by the channel it hits | - | - | - | - | "CW on GLONASS k=+1" | - | - | - |
| C/N0 drop per system (fact; the most-hit named) | L1 | L1 | L1 | Y | Y | L1 | L1 | Y |
| DME / TACAN replies = not a jammer | - | - | - | - | - | - | - | Y |
| notches, power inversion (array) | Y | Y | Y | Y | Y | Y | Y | Y |
| jammer / CW talkers with bearings | a | a | a | a | a | a | a | a |

The two-signal checks need a satellite's second signal tracked: beside the 12
/ 16 ranging slots (`cpu` Normal / High) and the SBAS GEOs' there is one slot
for a second signal (L1C of a GPS III / QZSS satellite, QZSS L1S), taken in
turns - one tracked 60 s gives way to the next and waits 5 min ("J02-L1S gives
its turn to G25-L1C"). Before, a rich L1 sky filled every slot with ranging
satellites: no L1C channel in any of the 18-satellite verification scenes, at
either `cpu` setting.

## Options

In the order `decoder --info` lists them (the decoder tab shows its labels).
The decoder row holds Band, Channels (exactly while Band is G1) and the
Systems chips - one pressed chip per
system searched; the rest are in the row's Settings panel, under their group
headings (`kp::Option` group / advanced; keys and values are as they always
were, so saved settings keep working).

Row:

| key | label | default | |
|---|---|---|---|
| `band` | Band | auto | auto (the band the VFO is on, else L1), L1 (1575.42 MHz: GPS, Galileo, BeiDou B1C, QZSS, SBAS, NavIC L1), B1I (1561.098 MHz, BeiDou), G1 (1601.719 MHz, GLONASS - `glo_window`'s channels), L5 (1176.45 MHz, NavIC); the list shows "L1 · 1575.42 MHz" etc. - picking one retunes the receiver there once (`Host::tune`) |
| `glo_window` | Channels | auto | which 4 FDMA channels the VFO takes on the G1 band: auto = k -2..+1 (1601.719 MHz), 1 = k -7..-4 (1598.906 MHz), 2 = k -3..0 (1601.156), 3 = k +1..+4 (1603.406), 4 = k +4..+7 (1605.094) (*GLONASS L1OF*); shown while Band is G1 - with Band = Auto on a GLONASS frequency the window is the one the VFO is on |

Group Systems (chips). At run time each chip shows that system's tracked
satellites as a badge - the number the Satellites row gives it; none at 0 or
while the system is off - and is dimmed ("inactive") while the band received
carries no signal of it, its tip saying where it is ("on the G1 band", "on
the L1 and B1I bands"; the bands each system has a supported signal on, from
the Band option's list). These states are sent once per output pass (1 s),
the SDK passing on only a change (`option_states` in decoder.cpp;
`kp::Host::option_state`), and stay through a retune: a band change shows
the old band's chips until the new band's first pass. Nothing is sent while
the plugin's own retune to a GNSS band is under way (picked on a VFO at
1090 MHz with Band = Auto); a VFO the user moves off every band after that
retune stays there (the retune is asked once per setting) and shows every
chip inactive:

| key | label | default | |
|---|---|---|---|
| `gps` | GPS | 1 | the GPS satellites (PRN 1-32) |
| `gal` | Galileo | 1 | the Galileo satellites (E1 OS / I/NAV, L1 band; *Galileo E1*) |
| `bds` | BeiDou | 1 | BeiDou: B1C on L1, B1I on its own band |
| `qzss` | QZSS | 1 | QZSS: its satellites (L1C/A or L1C/B), L1S and the QZSS L1C |
| `sbas` | SBAS | 1 | the SBAS GEOs (PRN 120-158): tracked and decoded, not in the fix |
| `irn` | NavIC | 1 | NavIC: L5 on its band, NVS-01's L1 SPS beside GPS |
| `glo` | GLONASS | 1 | the GLONASS channels on the G1 band |

Settings panel - Signals, Galileo OSNMA, Protection, Display, Performance:

| key | label | default | |
|---|---|---|---|
| `l1c` | L1C signals | 1 | the L1C signals (pilot + CNAV-2) of the GPS III and QZSS satellites tracked on C/A - not in the fix, their orbit checked against the C/A's |
| `sbas_corr` | SBAS corrections | 0 | 1 = SBAS corrections in the fix, 2 = also from a GEO in test mode (MT0) |
| `osnma` | OSNMA | 1 | authenticate the Galileo navigation data with OSNMA (*Galileo E1*) |
| `osnma_root` | More Merkle roots (hex) | "" | more OSNMA trust anchors beside the compiled-in operational root: 64-hex Merkle roots, comma / space separated (the next tree's before a Merkle-tree renewal, a test chain's) |
| `osnma_cold_start` | Without a PC clock | 0 | seed the OSNMA time from the receiver's own GNSS time (no PC clock / NTP; for recordings - needs `pc_clock` off) |
| `anti_jam` | Anti-jam | 1 | notches + power inversion (*Jamming detection*) |
| `pc_clock` | Compare with this PC's clock | 1 | the PC clock check (turn off for recordings / the debug playback) |
| `pos_tol` | Position check | 300 | the position check's distance: 100 / 300 / 1000 / 10000 m (at least 6 x HDOP x the range budget - 5 m, 50 m with GLONASS; no check beyond HDOP 10: *Spoofing*, position) |
| `sats_map` | Satellites on the map | 1 | the sub-satellite points on the map (with Plot on map) |
| `zenith` | No bearing above | auto | no DoA talker for a satellite too near the zenith: auto = where this array's azimuth-only bearing would be > 10° off (from the geometry fitted on the satellites; above 70° until then), 40 / 50 / 60 / 70 / 80 = above that elevation, 90 = off (*Near the zenith*) |
| `cpu` | CPU use | 1 | 0 = Low: 8 channels, 700 FFT/s of search; 1 = Normal: 12, 1500; 2 = High: 16, 5000 (x6 for a cold start); up to 3 SBAS GEOs and one second-signal slot beside them |

## Files

`gnss.hpp` constants, the systems and satellite keys / names (G05, S122,
E11, C30, J01, R07, I05), WGS 84 · `signals.cpp` the signal table (every
system's L1 / B1I / G1 / L5 signals: carrier, code, period, modulation),
the bands, the code, per-signal tuning and self-test registries (two
CodeRegs / SigTuneRegs of one signal fail the self-test) · `codes_gps.cpp`
GPS C/A + SBAS codes (IS-GPS-200 Table 3-Ia / RTCA DO-229 G2 delays) + their
self-test · `codes_gps_l1c.cpp` / `codes_l1c.cpp` L1C (Legendre / Weil codes,
L1CO overlay, the TMBOC mask) · `codes_qzss.cpp` / `codes_qzs.cpp` QZSS
L1C/A, L1C/B, L1S, L1C + their tuning · `codes_bds.cpp` BeiDou B1C (Weil) +
B1I (Gold + NH) codes, `codes_bds_b1c.cpp` / `codes_bds_b1i.cpp` their
registration (the library's self-test runs once, from the B1C file) ·
`sig_glo.cpp` / `codes_glo.cpp` the L1OF code registered for k -7..+7, the
GLONASS row's tuning (retry 5 s) + its self-test · `codes_irn.cpp` /
`codes_irn_reg.cpp` NavIC L5 Gold codes and L1 IZ4 codes + overlay, the
rows' tuning (`pull_refine`, L1's `AcqAid::FIX` + NVS-01's
nominal slot) · `codes_gal.cpp` / `codes_gal_reg.cpp` Galileo E1-B / E1-C
codes + CS25, registered · `nav_inav.cpp` the Galileo I/NAV decoder (word
codec, ephemeris / almanac, OSNMA page feed) · `osnma.cpp` the OSNMA receiver
(DSM-PKR / DSM-KROOT / TESLA / tags, Merkle trust anchor) · `crypto.cpp`
SHA-2 / SHA-3 / HMAC / AES-CMAC / ECDSA P-256 / P-521 ·
`replica.cpp` band-limited replica tables (BOC(1,1) / BPSK(2) at +-1.2 MHz;
complex ones for a carrier off the VFO's centre) · `eph.cpp` ephemerides of
every system (Kepler incl. CNAV-type terms, BeiDou GEO, GLONASS Runge-Kutta,
SBAS ECEF states; `Eph::msg` the message one came from), system times,
Klobuchar, troposphere · `navdec.cpp` the navigation decoder interface +
registry (shared ephemerides / almanacs / time relations, a module's own
state, spoofing hints, two NavRegs of one signal fail the self-test; the
two-message rule `eph_claim` / `eph_last` / `eph_store`) + the stand-in of a
signal with short symbols and no decoder · `nav_lnav.cpp` GPS / QZSS LNAV (L1
C/A and L1C/B): parity / fields / encoder, bit + frame sync, ephemeris
collector, the week's turn, a hook for a system's own subframe 4 / 5 pages ·
`nav_qzss.cpp` the QZSS pages · `nav_cnav2.cpp` CNAV-2 (L1C) + LDPC ·
`nav_glo.hpp` / `nav_glo.cpp` GLONASS navigation: string fields (ICD layout,
sign-magnitude), encoder + decoder, the string / time-mark / meander
receiver, ephemeris / almanac (-> Kepler form for the searches) / time
collection (string 1 confirmed, the time lent between satellites), re-keying
by slot, the module's spoofing hints, self-test · `nav_d1d2.cpp` /
`nav_d1d2_corr.cpp` BeiDou D1 / D2 (BCH, the D2 pages, the BDS ionosphere) ·
`nav_bcnav1.cpp`, `ldpc.cpp`, `bdgim.cpp` / `bdgim_corr.cpp` B-CNAV1, the
GF(64) LDPC, BDGIM · `sbas.hpp` the SBAS / L1S message fields, the codec API,
the decoded state shared by the decoder and the corrections
(`gnss::sbas::State`) · `nav_sbas.cpp` the codec (every message type,
encoder = decoder's inverse), the IGP bands, the PRN allocations, the decoder
(SBAS_L1 + QZS_L1S), the GPS time from the LNAV subframes 4 / 5 (an
`LnavPageReg` hook), self-tests · `sbas_corr.cpp` the corrections (a
`MeasCorrReg`) · `nav_irn.cpp` / `nav_irn_l1.cpp` / `irn_corr.cpp` NavIC L5
and L1 SPS messages, MT11's ionosphere · `fec.cpp` Viterbi / Hamming / BCH
helpers · `acq.cpp` parallel code-phase search (pffft, any code period, 1-10
periods coherent, pilot-only for B1C) · `receiver.cpp` rings, notches, antenna
covariance + power inversion, tracking (hard chips and band-limited,
secondary codes synced and wiped, the phase lock's limit scaled to short
sums, the false-lock watchdog), acquisition scheduling over the band's
signals (passes 8 x 1 / 8 x 4 / 8 x 10 ms, priority re-acquisition near the
last Doppler, the second-signal search; GPS + SBAS keep the GPS receiver's
scheduler, other signals get their own search lists sharing the budget,
channels per system, SBAS GEO slots), the captures (every antenna's prompt) ·
`pvt.cpp` least squares with a receiver clock per system, DOP, RAIM,
velocity, outside corrections (`MeasCorrReg`; `pvt_gps.cpp` the GPS-only
solver) · `monitor.cpp` the band · `spoof.cpp` the checks · `xsys.cpp` the
checks across systems and signals (time vs broadcast and its steps, each
system's own position, the time at the station without a fix, one
satellite's two signals) · `linalg.hpp`
Hermitian Jacobi / solve · `decoder.cpp` the plugin · `tools/gnss_gen.cpp`
the test scenes (+ a module `tools/gen_<sys>.hpp` per system) ·
`tools/testsignals.json` the debug playback's entries. Self-tests (ICD check
values): `GNSS_SELFTEST=1 decoder --file ...` prints them to stderr. A new
system is added as new files only (its codes, its navigation decoder, its
tuning through `SigTuneReg`) - the registration patterns are in the headers
of `signals.hpp` and `navdec.hpp`.

## Generator

`tools/gnss_gen.cpp OUT.cu8 --lat L --lon L [options]`: every antenna of
kraken_doa's UCA (cu8 sample-major + .json sidecar), a synthetic
constellation with real messages (or `--sky NAME:az:el[:cn0],...`: satellites
placed at those directions from the station, orbits built through them with
their system's constants; NAME as the plugin names satellites - G05, E11,
C30, J02, S122, R07 / Rk+3, I05 - or a bare GPS PRN), `--const SYS,...`,
`--band L1|B1I|G1|L5` (`--rf HZ` to centre it elsewhere), `--add L1C` (the
L1C of the GPS / QZSS satellites), transmit times from the satellite clocks,
Earth rotation, ionosphere / troposphere, the receiver oscillator
(`--clock-ppm`), `--jammer cw|chirp|noise|pulse` (`--jam-bearing`,
`--jam-jnr`, `--jam-at`, `--jam-freq`, `--jam-sweep-mhz`, `--jam-period-us`),
`--spoofer` (`--spoof-bearing`, `--spoof-db`, `--spoof-north/-east`,
`--spoof-at`, `--spoof-sys SYS,...`, `--no-genuine`, `--genuine-until T` - the
faked systems' genuine signals end at T s: a takeover -, `--spoof-dt-us DT` -
the spoofer's clock, default 3.9 us -, `--spoof-no-add` - its copies without
the added L1C: a C/A-only spoofer). Each system's signals
come from a module `tools/gen_<sys>.hpp` (the interface: `tools/gen_core.hpp`;
one module per system and band, one added component of a name - the
generator refuses two); the generator is one translation unit that includes
the plugin's sources (as the debug playback compiles generators):

- `gen_gps.hpp`: GPS L1 C/A + LNAV
- `gen_gal.hpp`: Galileo E1 (`--sky E11:az:el`): E1-B + E1-C band-limited
  BOC(1,1), CS25, I/NAV pages in the ICD's nominal sub-frame schedule (word 5
  twice, the almanac words 7 / 8 in even and 9 / 10 in odd sub-frames), WN /
  TOW rolled over at the week's turn; `--gal-ggto NS` (Galileo's time NS ns
  from GPS's, broadcast so), `--gal-ggto-bcast NS` (a different GGTO
  broadcast). `gal_osnma_gen.hpp`, with `--gal-osnma`: a TEST OSNMA chain (a
  test ECDSA P-256 key pair, a 16-leaf Merkle tree, DSM-PKR / DSM-KROOT,
  TESLA chain, MACK tags over the satellites' real navigation data; the test
  root is always 776532CE...BA87, printed and in the sidecar), the DSM blocks
  rotated over the satellites; `--gal-osnma-forge
  tag|nav|key|kroot|replay|strip` - with `--spoofer` only the spoofer's copies
  are forged (combine with `--spoof-sys GAL`), else every satellite
- `gen_glo.hpp`: GLONASS (`--sky R09:az:el` / `Rk+3`, `--glo-k SLOT:K` sends
  a slot on another channel, `--glo-bad-tb` puts every ephemeris 2 h off its
  strings' time; strings with real quantised fields, the almanac of all 24
  slots, Moscow time / N4 / NT)
- `gen_bds_b1i.hpp` (`--band B1I`): BPSK(2) band-limited to the 2.4 MHz (a
  Fourier-series chip table, +-1.2 MHz, ~83 % of the power), the NH code on
  D1, the D1 / D2 messages from the same layout tables as the decoder
  (`nav_d1d2.hpp`), almanac pages of the scene's satellites; GEO C01-C04 at
  140 / 80 / 110.5 / 160 E, IGSO C06-C10 around 118 E, a 24-satellite Walker
  MEO shell (a GEO's elevation follows from the station; GEOs below the
  horizon are left out; a direction that needs an inclination over 65.25 deg
  can't be encoded in the almanac); `--bds-igso`, `--bds-iono`, `--bds-a0gps`.
  The sidecar's truth carries each satellite's ephemeris fields as the
  message carries them (`eph`)
- `gen_bds_b1c.hpp`: `--sky C07:20:45,...` (C06-C10 and C56 IGSO, the other
  non-GEO PRNs MEO; GEO PRNs refused - they send no B1C), `--const BDS` (24
  MEO Walker 24/3/1 C19-C42 + 3 IGSO C06-C08). Data + pilot band-limited per
  PRN (windowed-sinc low-pass, `--bds-bw HZ`, default 1.1 MHz), 1/4 : 29/44 of
  the in-band power, the C/N0 asked = data + pilot in the band. Real B-CNAV1
  frames (the plugin's encoders): subframe 2 from the satellite's ephemeris,
  subframe 3 pages 1-4 in turn: BDGIM fitted to the scene's ionosphere
  (bounded least squares over the station's sky, 0.04-0.13 m rms;
  `--bds-iono a1,...,a9` sends given values instead), BDT - UTC, the scene's
  BeiDou satellites as reduced / midi almanacs, BGTO = 0; `--bds-sif PRN` sets
  that satellite's SIF. Frames and the secondary code start at BDT = 0 mod 18 s
- `gen_qzss.hpp`: QZSS (QZO / GEO orbits, L1C/A, L1C/B, L1S) and the L1C of
  GPS / QZSS satellites (`--add L1C`, CNAV-2); `--qzss-alert-at S`, `--qzss-ca-off S`,
  `--l1c-orbit-err M`
- `gen_irn.hpp`: NavIC L5 (GEO / IGSO orbits, `--irn-geo`) and NVS-01's L1 SPS
  (band L1, on its slot)
- `gen_sbas.hpp`: `--sky S122:az:el[:cn0]` places an SBAS GEO on the
  geostationary arc at that azimuth (the elevation follows; a direction no GEO
  has from the station: an inclined geosynchronous orbit through it, said on
  stderr, which sends no MT9 / MT17); `--const SBAS` the allocated GEOs above
  5 deg (at most 3). Every GEO sends the SBAS stream from the plugin's own
  codec on a 24 s schedule (MT1, 2-5, 6, 7, 9, 12, 17, 18, 24, 25, 26, 63).
  `--sbas-err M`: the GPS satellites fly orbits / clocks ~M m off their
  broadcast ones, the corrections carry the difference; `--sbas-mt0` test mode
  (MT0/2); `--sbas-mt9-static` SouthPAN's MT9 (its slot, no rates);
  `--sbas-ura N`, `--sbas-givei N`, `--sbas-spid N`; `--sbas-badcrc N` every
  Nth message's CRC broken; `--sbas-dump` every message to stderr (the
  decoder's `--opt sbas_dump=1` logs what it decoded the same way)

## Debug playback (`tools/testsignals.json`, 22 entries)

GPS: `gnss-open-sky`, `gnss-cw-jammer`, `gnss-chirp-jammer`, `gnss-spoofer` ·
GLONASS: `gnss-glo-open-sky`, `gnss-glo-cw-jammer`, `gnss-glo-spoofer` ·
BeiDou B1I: `gnss-bds-b1i-sky` (8 satellites incl. 2 GEOs, a BeiDou-only
fix), `gnss-bds-b1i-spoofer` · BeiDou B1C: `gnss-b1c-sky` (six B1C
satellites, BeiDou only at High CPU; ephemerides at 30 s, a BeiDou-only fix at
31 s, 0.4 m), `gnss-b1c-spoofer` (six GPS + four B1C, the B1C ones faked from
bearing 300) · QZSS: `gnss-qzss-sky`, `gnss-qzss-spoofer` · SBAS:
`gnss-sbas-sky` (two GEOs' message streams + seven GPS satellites, the
corrections on), `gnss-sbas-spoofer` (every PRN, the GEOs too, from one
direction), `gnss-sbas-geo-spoofer` (the station's own GEOs faked from
bearing 300, GPS genuine: the direction check) · NavIC: `gnss-navic-l5-sky`,
`gnss-navic-l5-spoofer`, `gnss-navic-l1-nvs01` (made for Auckland: the L1
search needs the receiver's own fix with the slot above its horizon) ·
Galileo: `gnss-gal-osnma-sky` (200 s on THREE antennas, r 55 mm - five would
be 5.8 GB, over the cache's 3 GB: ten Galileo with the test OSNMA chain + two
GPS, the other systems off; fix ~35 s, DSM-KROOT ~160 s, then every Galileo
satellite authenticated - in the first pass only: after the loop's seam the
signal's time is 200 s back), `gnss-gal-osnma-forgery` (260 s on TWO
antennas, 2.5 GB, r 47.5 mm as a ULA - the playback needs at least two: seven
Galileo with the test chain, E01's navigation data forged
(`--gal-osnma-forge nav`); offline the first fix at 35 s, the six genuine
satellites authenticated at 130 s, "⚠ OSNMA: TAG FAILED: E01 tag 1 ... booked
to E01" and SPOOFING LIKELY at 131 s - every expect row; no spatial finding
with the two antennas. Through the pipeline the verdict came at 131-192 s: a
satellite found late misses the DSM blocks of the first sub-frames, each sent
again a DSM cycle - 90 s - later; it was 200 s long, and 192 s was 8 s before
its seam), `gnss-gal-spoofer` (40
s: a spoofer of every Galileo PRN +6 dB from bearing 300, OSNMA stripped from
its copies; OSNMA plays no part in the verdict - the one-direction,
second-signal and position checks do).

kraken_doa starts the decoder ~1.2 s into a playback (the session is set up
then), and after every loop seam the satellites are found again within ~0.3 s
but need ~2 s more for their bit / frame sync: a message whose only frame of
the loop starts in its first ~2 s is never read. The B1I entries therefore
start at GPS TOW 180010 (BeiDou D1 subframe 1 and the D2 GEOs' page 1 at 4 s;
it was 180012 - 2 s, and only the IGSO / GEO ephemerides came through the
pipeline, no fix). The GLONASS CW entry's line is the talker `CW on GLONASS
k=-1` (named by the FDMA channel it hits). The QZSS spoofer's L1C/B satellites
aren't tracked within its 30 s loop at the default `cpu`: with two QZSS
satellites there is no one-direction group (no `Spoofer` talker) - its entry
checks the `In-band signal` talker (the spoofer's PRNs together) at 300 and
"QZSS left out of the fix". Its J02 is at 60° (70° in the QZSS sky): with
four genuine satellites the array isn't fitted, and the zenith rule's default
then holds a satellite above 70° back from the DF list once its ephemeris
gives the direction - at 70° the "J02 @ 300" row failed from ~30 s on. An
entry's bearing rows belong to satellites below the zenith limit of its
array (66° for the 0.08 m UCA when fitted, else 70°).

## Tests

Windows PC (Ryzen 9 9950X3D), offline `decoder --file ... --channels 5 --uca
0.08` unless one antenna is said. C/N0 = the scene's; the decoder reads 1-3 dB
lower on band-limited signals.

### GPS (2026-10-21)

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
| end to end: the 4 GPS entries through a TEST kraken_doa's debug playback (other ports, the live stack untouched), station set, 70-90 s each | 24 / 24 expect rows: open sky / CW / spoofer 0.0-0.2° off, the chirp's Jammer 0.0, G21 +0.6, G29 +3.9° (tolerance 5); the fix held through every loop seam (3D, 7-9 satellites; the 26 s-off satellites left out), open sky ends "suspicious: GPS time jumped" (a loop), the spoofer SPOOFING LIKELY (all 9 PRNs from one direction, the fix 3 km off), the decoder "receiving" from 3-5 s in every scene, no crash, no dropped samples; plugin 5.6-10 % of a core, kraken_doa ~20 % |

CPU (5 antennas, 10 GPS satellites): the plugin's own work ~5 % of a core
(tracking 2.1 %, search 1.6 %, monitor 0.8 %, sample rings 0.6 %); end to end
the plugin process 5.6-10 % (the most under the CW jammer, with the searches
restarting at every loop seam; kraken_doa ~20 % for the playback); expect
~3-4x that on a Raspberry Pi 5 core, plus kraken_doa's 48 MB/s of every
antenna on the pipe (as with ism / adsb / lora).

### GLONASS (2026-10-22)

| test | result |
|---|---|
| generator: 4 satellites k -2..+1 (R09 47, R16 44, R11 41, R01 38 dB-Hz, 5 antennas, 50 s) | acquired in 0.35-0.76 s; ephemerides at 28.8 s (the frame's strings 1-4), every field = the generator's (22 per satellite, 4 / 4); first fix at 31 s, 2 m horizontal, height 47 vs 30 m (the ionosphere, not modelled by GLONASS; a scene without it: 4 m / 31 m); bearings 49.8 / 319.9 / 139.9 / 230.0° (truth 50 / 320 / 140 / 230); renamed Rk-2 -> R09 etc. |
| window 3 (1603.406 MHz, k +1..+4, `glo_window=3`) | 4 satellites, fix 6 m, bearings 50.1 / 300.2 / 210.2 / 120.1° (truth 50 / 300 / 210 / 120); `band=G1 glo_window=2` asks for 1601.156 MHz |
| the verification's independent generator (numpy, real BRDC00WRD 2026/293 records, its own light time / string timing; nothing from the plugin) | fixes 0-3 m at Auckland / Helsinki, across Moscow midnight and the GPS week; bearings within 0.5° (to 67° elevation); deliberately wrong clock signs / time-mark position: 191 km / 1.5 km / 406 m - the timing is pinned |
| outage (independent generator, one antenna, 75 s: R15 off 0-8 s, R16 off 12-20 s) | R15 found at 13.8 s (was 24.3), R16 again at 24.3 s (was 39.5), R16 timed by R09's string at 28.1 s (before: its own string 1 at ~61 s); first fix at 42 s (was 66), 3 m |
| weak, one antenna | acquisition to 27-28 dB-Hz. Independent generator (33 / 31 / 30 / 29 dB-Hz, 75 s, 0.5 ppm clock): all four locked, strings and ephemerides, first fix at 42 s, 9 m (before the 5 s retry: the 29 dB-Hz one never decoded, no fix); its 28 dB-Hz satellite is acquired but not locked. The plugin's generator (36 / 33 / 30 / 27 and 32 / 31 / 29 / 25 dB-Hz): locked + ephemeris at 32-33 dB-Hz and above, at 29-31 dB-Hz the pull-in ended 50-100 Hz off (*Limits*) |
| CW 1 kHz above channel k -1 (inside R16's signal), J/N +25 dB from 200° | notched at 5.2 s, `CW -280 kHz` (named `CW on GLONASS k=-1` since the per-system jamming work) at 200.0°, every satellite kept, ephemerides at 28.8 s, fix 10 m, bearings within 0.3°; no spoofing sign |
| jammers with anti-jam off and on (CW +15 / +20 dB inside k -1, chirp +20, pulsed +20, noise +15 dB) | no second signal counted in any (with anti-jam off 9-10 of 10-11 searches "found" the line, all rejected as no peak); CW notched / array nulls with anti-jam on; under the +20 dB chirp only 1 of 4 ephemerides in 30 s (anti-jam on or off: the strings fail) |
| wideband noise J/N +15 dB from 100° | anti-jam on at 6.0 s, `Jammer` at 100.0°, fix 2 m, bearings within 1.7° |
| spoofer at 300°, every channel +6 dB, as seen 3 km north (`--spoof-sys GLO`) | "one direction" at 5 s -> SPOOFING LIKELY (score 4); every satellite and `Spoofer` at 300.0°; the genuine signals as second signals (-4.7 chips); the fix 3.0 km off at 33 s. The verification's independent spoofer (+3 dB): two signals at 3 s, one direction at 5 s (score 6), 3.0 km at 16 s |
| R09 sent on k 0 beside R15 (their Dopplers 7.2 kHz apart; independent generator) | "two signals of one PRN: R09 (-220.0 chips, -7176 Hz, 41 dB-Hz)" at 16 s (the whole-range search of the channel; before: R15 never seen) |
| R03 sent on k 0 (its almanac: k +5); every ephemeris 2 h off its strings | "R03 on channel k +0, its almanac gives it k +5" at 43 s (the almanac's string came then); the tb check on all 4 at 29 s (score 4), below the horizon (-8°: the 2 h-off orbit), no fix |
| loop seams, live mode (`--serve`, every antenna): the open-sky playback scene 60 x (24 min), the verification's 30 s scene 120 x (1 h) | 0 spoofing events, a fix at every loop's end (0-3 m); before: "suspicious" ~45 % of the time, 13 x "SPOOFING LIKELY" |
| real recording: Pocket SDR `G1_20220114_004823_12MHz_IQ.bin` (30 s, 12 MHz int8, 1602 MHz; converted to 2.4 MHz at 1601.719 MHz, one antenna) | k 0 / +1 acquired at 0.43 / 0.47 s (+509 / +1663 Hz, 51 dB-Hz); time mark at 2.7 s; renamed R15 / R05 by string 4 at 10.4 s; 27 strings, all passing the Hamming check (none corrected); both ephemerides (tb 03:45 Moscow) = the broadcast records of the day (DLR BRDM00DLR 2022/014: positions, velocities, accelerations, tau, gamma, k - to the files' last digit); time 03:48:24 Moscow at the start, date 2022-01-14 (N4 7, NT 745); tau_c +1.9 ns, tau_GPS +25.1 ns (RINEX: GLUT -1.86 ns = -tau_c, GLGP -25.15 ns = -tau_GPS); the almanac's k for R11 / R12 / R13 / R14 = 0 / -1 / -2 / -7 as in the records. No fix (2 satellites) |
| the same recording with R14 (k -7) and R04 (k +6) shifted into the window by whole channel spacings (the verification's composite, time kept) | all 4 ephemerides at 10.4 s (= BRDM00DLR to 1e-5 LSB); "R14 on channel k -2, its almanac gives it k -7" at 29 s - right: the composite moved it; no fix (PDOP 142: the geometry); with the station from the same site's GPS fix the four receive times agree within 78 m |
| real recordings (2 s, `kraken_2p4`) | NT1065 1601.4375 MHz: k -1 / 0 at +1233 / -2767 Hz (the research: 1255 / -2748); Pocket SDR 1602 MHz: k 0 / +1 at +517 / +1670 Hz; bladeGPS 1603.6875 MHz: k +3 at +1797 Hz (1777) |
| bladeGPS (MIT fork, an independent implementation) from the real BRD400DLR ephemeris of 2026-10-20 14:00 GPST, Auckland, the 4 satellites then in k -2..+1 (R13, R12, R11, R01, 17-70° elevation), 45 s, one antenna, 45 dB-Hz | ephemerides at 25.8 s, every field = the RINEX record; GPS time right. Its scene gives a fix 182 km off: the fork sets the code phase to +pseudorange (not -) and times the data by the geometric transmit time (without the satellite clock), and adds GLONASS's J2 term with the wrong sign; patched in a scratch copy: 5 m (the same three bugs put its GPS-only scene 99 km off; patched 0 m) |
| debug playback entries (3, through `make_testsignal.py`) | 576 / 384 / 576 MB, ~24 s each to generate; offline: renamed + ephemerides at 11.8 s, fix at 14 s (2 m / 8 m), bearings within 0.3°, CW at 200.0° notched, spoofer flagged at 5 s (every talker 300 ± 0.5°) and the fix 3.0 km off at 16 s |
| GPS with GLONASS in the plugin (regression of the 12 stored GPS scenes, `--opt glo=0` and on) | identical output, both (L1 holds no GLONASS channel; the core's second-signal rules keep the GPS spoofer's G02 finding - its peak 1.59 x elsewhere, the tracked one at 46.8 dB-Hz in the block) |

CPU (5 antennas): a G1 window with 4 GLONASS satellites 7.2-7.6 % of real
time offline (monitor 0.20 s, rings 0.19 s, tracking 0.19 s, search 0.02 s - 4
searches - per 24 s; the G1 band with `glo=0`: 6.5 %); 2 satellites and 2
empty channels 7.3-7.5 % (the 5 s retry: +0.3-0.5 %). Live mode (`--serve`),
1 h of the 30 s scene looped: 165 s of wall time, 4.6 % (the Python feeder
included).

### BeiDou B1I (2026-10-22)

| scene | result |
|---|---|
| self-tests (`GNSS_SELFTEST=1`) | the codes' ICD / check values, NH on D1 PRNs only; 13 D1 / D2 test-vector subframes bit for bit (encoder + decoder), ML correction, words 1-5's corrections, orbits, almanac / UTC pages, the ionosphere model, another message's ephemeris under a B1I key |
| sky, 11 satellites (8 D1 MEO / IGSO + 2 GEOs + C20 at 70 deg), 36-46 dB-Hz, 80 s | all acquired 0.35-5.7 s, NH synced; 35 ephemeris fields of all 11 = the generator's; D1 ephemerides at 32.1 s, GEOs 41.7 s; first fix 33 s 0.9 m / -1 m (before the first-fix ionosphere: +10 m), final 1.2 m / -3 m (HDOP 0.9, 0.4 m rms); bearings within 0.1 deg up to 56 deg elevation, GEOs included (C20 at 70 deg: beyond the array) |
| verifier's independent generator, Auckland, 13 satellites, 80 s | 12 tracked (12 slots: C25, the weakest at 38.8 dB-Hz, left out), all in the fix; first fix 1.1 m / +1 m, final 0.7 m / -1 m; bearings within 0.1 deg (C31 at 72 deg: beyond) |
| playback `gnss-bds-b1i-sky` (generated by make_testsignal.py, 32 s; and looped 3x) | D1 ephemerides 20.1 s, fix 21 s (34 m, truth 30), GEOs 29.7 s, bearings within 0.1 deg; looped: "fix again" at 47 / 79 s (33 m - before the first-fix ionosphere 46 m), no false spoofing sign at the seams. Through kraken_doa (2026-10-23) that scene gave no fix: its only D1 subframe 1 came 2 s in, before the decoder (started ~1.2 s into a playback) or a channel found again after a seam had its frame sync - the entry starts at TOW 180010 now (subframe 1 at 4 s): fed live (`--serve`) from 0 / 1.3 / 2 s in, the fix at 21-22 s and every ephemeris by the second pass |
| D2 page judging (decoder fed independently encoded prompts, 8 seeds x 180 s) | GEO ephemeris at Eb/N0 4.0 / 4.5 / 5.0 dB: 0 / 0 / 1 of 8 -> 2 / 4 / 8 of 8; at 6 / 7 dB 100 / 60 s -> 66 / 41 s; D1 unchanged |
| weak GEOs, 1 antenna, 180 s (C01 35, C04 34, C59 33 dB-Hz + 4 strong D1) | D2 ephemerides C01 80.7 -> 62.7 s, C04 161.7 -> 101.7 s; C59 (33, 16 deg) not acquired |
| weak D1, aided, 1 antenna, 330 s (5 strong + C25 33, C24 32, C21 31, C22 30, C23 29 dB-Hz) | first fix 42 s; C25 / C24 found 45 / 99 s by aided 10 ms searches (peak 9-10x the mean; the 1 ms search: ~2x); C21 and C23 (29 dB-Hz) 16-22 s after their almanac pages (from the GEOs' D2 SF5), C23's ephemeris at 302 s - before: C23 never; C22 not found (its scene orbit can't be encoded in the almanac) |
| weak, 1 antenna, 180 s, 14 satellites | blind: D1 to 33-35 dB-Hz (C13 35 at 33 s, C21 33 at 42 s; C14 34: not in 180 s); D2 ephemerides to 35 dB-Hz (34: frame sync only); tracking holds ~29-31 dB-Hz |
| strong GEOs (C01 55, C04 52 dB-Hz; verifier's generator, 60 s) | before: a false "two signals of one PRN: C24" (33 dB-Hz) - SPOOFING suspicious; now no spoofing sign |
| CW jammer +150 kHz, J/N +25 dB, at 5 s | notch at 5.24 s, "JAMMED: CW", satellites within 0.2 deg, fix; the false "two signals of one PRN: C04" (its check's block 5.02-5.04 s, before the notch) gone: no spoofing sign |
| noise jammer J/N +15 dB | anti-jam ON (nulling), every ephemeris equal, fix 2.0 m, bearings within 0.5 deg |
| spoofer `--spoof-sys BDS` +6 dB, 3 km north | SPOOFING LIKELY at 5 s (one direction), every satellite at 300 deg, the spoofer's second signals (C04, C22, C35, C42), the fix 3.0 km from the station flagged at 35 s |
| real: Pocket SDR B1I 30 s (2022-01-14, 12 MHz -> 2.4 MHz; the receiver at 35.873 N, 138.390 E, 1002 m - the verifier's own solve) | 12 slots: 14 satellites found, C59 (45 dB-Hz) takes C03's slot (40), C41 (45) C08's (38); 16 slots (`cpu=2`): 17 satellites found (4 GEO + 13 MEO / IGSO; C59 takes C09's slot), the three GEO D2 ephemerides of C01 / C03 / C04 at 29.3 s - every field of C01 = BRDM00DLR 2022/014; D1: no ephemeris (its subframe 1 starts 24 s in); no spoofing sign. The verifier's own solver with the decoder's transmit times and the broadcast ephemerides: 16 satellites (3 GEO, 13 D1), 1.1 m rms residuals - the D2 SOW rule and the D1 timing hold on a real signal |
| Siren (NSL-SDR) 2 s / 60 s | its satellites at 44-55 dB-Hz acquired; three cross-correlation channels (C06 / C09 / C27 next to the 54 dB-Hz C08 / C31) dropped as such after 0.5 s (and again each 20 s retry); Siren's B1I messages carry GPS ephemerides (a Siren bug) - no fix possible |
| bladeGPS (beidou-b1i) | ephemerides = the RINEX, its pseudoranges 0.3-1.4 ms inconsistent (the simulator) - no fix |
| GPS regression (12 scenes) | identical with `bds=0` and with it on |
| CPU (5 antennas) | 11 B1I satellites 12.8 % of real time (tracking 3.2 s, acquisition 1.1 s per 80 s), 12 satellites 13.3 %; 10 GPS satellites 9.5 %; B1I tracking ~2.2x GPS per satellite (the band-limited replica) |

### BeiDou B1C (2026-10-22, Auckland unless said)

- Self-tests: signals, nav_bcnav1, navdec, eph, codes_gps, codes_bds_b1c (378
  ICD check values), bdgim - all ok.
- B-CNAV1 against an independent encoder (the research's Python, 400 random
  frames, every field over its range, all four pages): 22 100 field
  comparisons, 0 differences. Through the decoder: every frame down to data
  Es/N0 -1.5 dB (= ~24 dB-Hz of the whole B1C in band), 83 % at -2 dB, 38 % at
  -2.5 dB, no wrong time or ephemeris at any level; one frame's subframe 1
  erased: 118 / 118 subframes (before: 116 + a failed frame).
- Every generated scene below: the 23 ephemeris fields of every B1C
  satellite = the generator's.
- GPS + B1C (6 + 6, 120 s): fix with 12 satellites 0 m from the station,
  BeiDou - GPS -0.7 ns (truth 0), every bearing within 0.1 deg; B1C acquired
  12-37 s after the start (GPS's first at 0.5 s).
- B1C alone (5 satellites at 38-44 dB-Hz, 120 s): bearings within 0.1 deg, fix
  0.9 m horizontal, height -1 m with BDGIM (+4 m without), first fix at 67 s
  (4 satellites; acquired 12-81 s).
- False locks (ten B1C-only skies, 12 satellites each, 100 s, 1 antenna):
  satellites not in the fix at the end 13 of 120 -> 0 of 120.
- Channels (8 GPS + 9 B1C in view, 300 s, `cpu` Normal): 6 GPS + 6 B1C
  tracked, all 12 with an ephemeris (B1C acquired 35-47 s, decoded at 66 s;
  the two lowest GPS - 6 deg - gave their slots), every bearing within 0.1 deg
  (before: 8 GPS + 4 B1C).
- Weak B1C beside strong GPS (one at 42 dB-Hz, eight at 36-27 dB-Hz): 5
  antennas, 240 s - found 36 / 34 / 31 dB-Hz (92-127 s) and decoded; 1 antenna,
  360 s - found and decoded 36 / 34 / 32 / 31 / 30 dB-Hz (the last two by
  aimed searches after the first almanac pages), 29 / 27 dB-Hz not found.
- Jammers (J/N at the antennas): CW at +760 kHz (B1C's spectral peak) +30 dB -
  notched, every satellite kept, the jammer at 120.0 (truth 120); wideband
  noise +20 dB - anti-jam's null, bearings within 0.5 deg, the jammer at 200.0.
- Spoofers: BeiDou faked +3 dB beside the genuine signals - "two signals of
  one PRN" for all six, SPOOFING LIKELY at 53 s, the genuine bearings kept;
  BeiDou faked +6 dB without the genuine ones - "from ONE direction" at 36 s,
  the six left out of the fix, the fix stays GPS's 0 m from the station (was
  2.4 km off), the Spoofer talker at 300.0; every system faked +6 dB - SPOOFING
  LIKELY at 41 s. `--bds-sif 11`: C11 "UNHEALTHY", out of the fix.
- GPS beside B1C (26 weak GPS-only skies, 31-33 dB-Hz, 1 antenna, 90 s):
  `bds` off - fixed 26 / 26, first fix median 49.5 s; on - 25 / 26, 46 s
  (mean 52.6 vs 50.7 s). The one lost fix and most slow ones are C/A channels
  held in a false lock after a coarse first-pass detection - 5 of them with
  `bds` off, 4 on (a GPS-core matter). The regression's GPS scenes with `bds`
  off: 12 / 12 identical to the core's baseline.
- Real recording (*BeiDou B1C* above): eight B1C Dopplers vs the IGS
  broadcast orbits - common offset -216.5 Hz, spread 2.6 Hz.
- CPU: a B1C channel's tracking costs ~3 GPS channels' (the 8 GPS + 9 B1C sky,
  300 s, 5 antennas: `cpu` Normal 13.2 % of real time with 6 GPS + 6 B1C vs
  9.6 % for 8 GPS alone; High 14.4 % (8 + 8) vs 10.2 %; tracking 14.7 vs 4.9 s,
  acquisition 2.7 vs 2.2 s).

### QZSS + L1C (2026-10-22, Tokyo)

- `GNSS_SELFTEST=1`: codes_qzss (codes, keys, TMBOC mask 1240 chips, QZS-1
  unmasked), codes_gps_l1c, nav_qzss (pages, almanacs, SV 51 / 55 / 56),
  nav_cnav2 (subframe 2 / 3 round trips, LDPC), navdec, eph: all ok.
- Sky, 66 s, 7 GPS + 5 QZSS (2 L1C/B): first fix 29 s; LNAV ephemeris of
  every QZSS satellite field by field equal to the generator's, CNAV-2 within
  half an LSB; QZSS-only fix (`gps=0`) 5 satellites; bearings J03 210.0, J04
  (L1C/B) 100.1, J07 160.1, J08 (L1C/B) 115.0 (truth 210 / 100 / 160 / 115;
  J02 at 70° elevation not checked); CPU High: all 5 QZSS + 4 L1C tracked.
- Jammers: CW +150 kHz J/N 25 dB (notch, `CW +150 kHz` talker at 120.0°, fix
  29 s, QZSS bearings kept), wideband noise J/N 15 dB (anti-jam, `Jammer`
  120.0°, fix 7 satellites).
- Spoofer of QZSS only (`--spoof-sys QZSS`, +6 dB, 3 km): a weak in-band
  signal from one direction (2 s) -> SPOOFING LIKELY; "J02, J03, J07 arrive
  from ONE direction" and the residuals (865 m rms) at the fix; QZSS talkers +
  `Spoofer` at 300°, GPS at their own bearings (in the combined build: *All
  systems in one build*).
- Alert flag from 40 s: "alert flag set - not used" for each QZSS satellite,
  UNHEALTHY, the fix GPS only. L1C orbit 2 km off its LNAV: "its L1C (CNAV-2)
  orbit 2004-2132 m from its C/A's" for G29 / J02 / J03 / J07, SPOOFING
  LIKELY.
- Weak (one antenna, 90 s): L1C/A ephemeris + fix down to 29 dB-Hz, L1C/B 31
  dB-Hz, CNAV-2 at ~30 dB-Hz (pilot + data); L1S found to ~32 dB-Hz (not
  decoded that weak).
- Real (Pocket SDR, Japan, 2022 1.5 s / 2021 0.5 s): J01-J04 / J02, J03, J07
  and L1S of J01-J03 acquired, Dopplers within ±18 Hz of the broadcast
  ephemeris (L1S ±8 Hz; J07 +45 Hz in 0.5 s) - too short for frames. No
  simulator covers QZSS or L1C: everything else is the generator's.
- GPS with `qzss=0 l1c=0`: the 12 regression scenes identical to the plugin
  without QZSS; the generator's GPS output byte-identical.
- CPU (66 s, 5 antennas, decode time; a shared PC, ±20 %): GPS only 6.1 s,
  + QZSS 6.7 s, + L1C 7.4 s; CPU High 6.8 -> 9.5 s.

### SBAS + QZSS L1S (2026-10-22)

- Self-tests, every line ok: every message type round-trips (100 random field
  sets each); the research's own encoder's 6 example messages re-encoded bit
  for bit; 8 real MSAS messages (MT1, 2, 7, 9, 17, 18, 25, 26 of RTKLIB's BSD-2
  test log) = the research verifier's values; symbol streams through the
  decoder (the research's: 5 / 5 decided messages; ours at Es/N0 +2 dB 39 /
  40, the time, MT9 -> ephemeris); a 1 ms slip mid-stream (33 / 40 messages, a
  -1 ms timing jump), Es/N0 shown 8.0 dB for 8, GPS time going back 120 s;
  SLAS messages through the L1S decoder; the pierce point and grid
  interpolation.
- The 160 real MSAS messages of that log: every field of MT1, 2-5, 7, 9, 17,
  18, 25, 26 = an independent Python decode of the layouts (160 / 160);
  through the decoder as one symbol stream: 160 / 160 (the verification also
  ran 4800 + 4000 messages between the C++ codec and an independent Python
  one: identical).
- Generated, Auckland, 90 s, three GEOs (44 / 40 / 38 dB-Hz) + eight GPS
  satellites flying ~5 m off their broadcast orbits / clocks: GEOs acquired
  at 7.7-9.5 s, messages from 9.4 s, their time at 27 s; 239 messages
  decoded, every one = the one generated (189 at their GPS second, 50 before
  the time was known), 0 wrong (MT1, 2, 6, 7, 9, 12, 17, 18, 24, 25, 26, 63);
  MT9 143.83 / 127.54 / 166.88 deg E = the encoded; bearings 45.0 / 61.1 /
  13.0 deg (truth 45.00 / 61.00 / 13.00); the fix 5 -> 1 m from the station,
  residuals 2.7 -> 1.1 m rms with `sbas_corr=1`; one antenna, four seeds: 5 /
  4 / 3 / 7 -> 1 / 0 / 0 / 2 m, residuals 1.8 / 2.7 / 1.3 / 1.4 -> 0.3 / 0.6 /
  0.7 / 0.8 m rms.
- GEOs at 12 channels (the default): Tokyo, Singapore, Reykjavik,
  Invercargill 3 / 3 each (before the GEO slots 2 / 3, 1 / 3, 2 / 3); bearings
  within 0.18 deg up to 49 deg elevation (Reykjavik's GEOs at 16-18 deg:
  within 0.09); Singapore's at 78-82 deg are beyond this small array.
- Independent GEO signals (the verification's generator on a GPS scene):
  static-MT9 GEOs inclined 6 / 3 deg read -175 / -87 Hz against 668 / 676
  allowed - no finding (the old 150 Hz flagged the 6 deg one); bearings 45.4 /
  61.7 / 12.8 (truth 45.36 / 61.75 / 12.81); a GEO silent 30-50 s re-acquired
  at 51.7 s (before: not by 90 s).
- Weak: a GEO at 36 dB-Hz acquired at 8 s (79 messages of 80); 34 / 32 / 30
  dB-Hz not found in 90 s. The decoder alone (ideal tracking): 100 % of the
  messages down to Es/N0 +1 dB (28 dB-Hz), 97 % at 0, 82 % at -1, 38 % at -2.
- Jammers: CW +150 kHz J/N 25 dB (notched) and noise J/N 20 dB (nulled) from
  20 s: every GEO keeps decoding (46-50 of ~50 messages), bearings within 0.1
  / 0.5 deg.
- Spoofers: every PRN incl. the GEOs from one place - one direction (13 PRNs),
  SPOOFING LIKELY at 5 s; the GEOs only, the genuine ones gone, Auckland's
  S124 / S139 / S141 (8-20 deg apart): the direction check at 34 s
  (signatures 0.02-0.10 of their orbits', 60-78 deg off, the array fitted on
  8-9 satellites); 6 dB over the genuine ones: at 49 s; clean skies and the
  jammer scenes: every GEO 0.99-1.00, no finding.
- Every message's CRC broken (three GEOs, 42-44 dB-Hz): kept, "no message
  passed its CRC in 30 s at Es/N0 16 dB" at 39-41 s. Tokyo (three GEOs at one
  Doppler): no false "two signals of one PRN" any more (G05 +585 Hz, 33 dB-Hz
  before). A 10-minute recording looping four times: the GEOs' time back 33 s
  after each seam, never wrong (before: 120 s off for 57 s after a seam). A 1
  ms slip: 49 / 59 messages, a -1 ms timing jump (before: none after the
  slip); 2 ms: 57 / 59.
- Real: the ION GNSS SDR RTL-SDR sample (EGNOS, 2017, 40 s resampled to 2.4
  MHz, one antenna), GPS on: S120 / S123 / S136 tracked and decoding (31 / 31
  / 30 messages; before the GEO slots S120 only), the fix 4 m from the site,
  Doppler against the orbit +3 / -1 Hz; GPS off: also S147 (test mode), S123's
  MT9 at 31.52 deg E (Astra 5B: 31.5), S136's at 5.00 (SES-5: 5), S136 in test
  mode MT0/2. Pocket SDR's E1 1.5 s (GPS off): S130 (44 dB-Hz) and S128 found.
  No third-party simulator makes SBAS.
- GPS: regression 11 / 12 identical with SBAS on (the spoof scene's S128
  false alarm gains its decoder's two detail lines), 12 / 12 with `sbas=0`
  against the base build with `sbas=0`; the generator's GPS scenes
  byte-identical.
- CPU (90 s, 5 antennas, 7 GPS + 3 GEOs): 7.7 s of process CPU, tracking 1.53
  s; with `sbas=0` 7.1 s, tracking 1.05 s - three GEOs ~0.7 % of a core here.

### NavIC (2026-10-22)

- Self-tests: `nav_irn` (SF1, SF2, MT26, MT11, MT0 bit for bit = the
  research's independent encoder with I10's real 2026-10-20 values; fields +
  the FEC chain back; idle patterns), `nav_irn_l1` (SF2 bit for bit, MT17,
  both interleavers' 1800-symbol frames), `codes_irn` (Table 7 / Tables 7-9),
  `signals`, `navdec`, `eph`, `codes_gps`. The verifier's independent check:
  1600 random L5 subframes and 120 L1 frames against the research's Python
  codec, equal.
- Generated sky (the playback entry gnss-navic-l5-sky as make_testsignal.py
  builds it, Bangalore, six satellites 36-44 dB-Hz): all acquired in 0.7 s,
  six ephemerides at 27.1 s - 25 / 25 fields of each as encoded -, a
  NavIC-only fix at 28 s (~1 m), bearings within 0.1 deg (I06 at 65 deg
  elevation too).
- The verifier's independent L5 scenes (own orbits / clocks / group delays,
  real BRD4 orbits for I02 / I09 / I10): Bangalore 1.6 m, Auckland with a +0.4
  ppm oscillator 5.8 m, all six satellites in the fix in each, bearings within
  0.4 deg up to 61 deg elevation (1.1 deg at 80 deg); the satellites that had
  sat 40-113 Hz off (I06, I09, I05) now track at their Doppler.
- False locks (15 s, six satellites, phase lock read at the end): 37 dB-Hz
  five antennas 9 of 60 -> 0 of 60; with the refine switched off the watchdog
  alone also 0 of 60 (9 moves, each 90-130 Hz off); 35 dB-Hz one / five
  antennas 0 of 48.
- Weak (one antenna, 75 s, six satellites at one level): 33 dB-Hz - six
  acquired, six ephemerides, fix 28 s; 31 - six, four, fix 65 s; 29 - four,
  three, no fix; 27 - two, none; 25 - none.
- Jamming (five antennas, from 5 s, bearing 210): CW +150 kHz J/N +25 dB -
  flagged at 6 s, notched, the CW's talker at 210.0, every satellite tracked,
  fix 28 s, bearings within 0.7 deg; wideband noise J/N +15 dB - flagged, the
  array's null on, the jammer at 210.0, I09 (in its direction) lost with it,
  fix 28 s; a clipped CW (8-bit-saturating) - "CW, J/N +60.0 dB - the receiver
  is SATURATED" (was +302 dB, an "in-band signal").
- DME: two stations (89X 1176 MHz +14 dB peaks from 230, 90X 1177 MHz +12 dB
  from 120, ~2800 pairs / s) - "DME/TACAN pulses (X channels 1176 / 1177 MHz
  ...) - not a jammer", their talkers at 230.0 / 120.0, all four satellites
  locked and in the fix at 28 s (before: two of four 100 Hz off); the
  verifier's DME scenes (+11 / +21 dB peaks) - all six locked, fix 28 s, the
  DME at 227.4 / 230.1 (truth 230). On L1 a jammer of DME-like pulse pairs
  stays "pulsed" with a Jammer talker at its bearing (100.0, truth 100).
- Spoofer (every NavIC PRN from one transmitter at 120, +6 dB, 3 km north): a
  weak coherent in-band signal 1 s, "ONE direction" + GNSS SPOOFING LIKELY 5 s,
  the second signal of a PRN confirmed 8 s, uniform C/N0 9 s, every PRN at
  119.7-120.0, the fix 3.0 km north at 28 s.
- Clean sky 600 s (one antenna): 2 one-off second-signal findings, none
  confirmed - no spoofing alarm (before: 3 "two signals of one PRN" in 900 s).
- NavIC L1 (GPS + NVS-01 on its slot, Auckland): GPS fix 22 s, I10 found 24 s
  (the first search after the fix), overlay 29 s, its first L1 frame 57 s (the
  ICD's interleaver reading found), I10 in the fix (NavIC - GPS -2.0 ns),
  bearing 60.0 (truth 60); the verifier's own L1 signal: I10 found 2 s after
  the fix, bearing 60.8 (truth 60.85).
- **Real NavIC L5** (Zenodo 10.5281/zenodo.5699785, A. Dey, CC-BY-4.0; 113 s,
  int16 4 MHz converted to 2.4 MHz cu8): I01-I07 + I09 acquired in 0.4 s,
  seven ephemerides at 49 s, a NavIC-only fix 15.39281 N, 73.87982 E (7
  satellites, HDOP 1.5, residuals 2.1 m rms) on 2019-05-08 04:26:33 UTC (the
  leap seconds from MT9 / MT26) - in Goa, India (the record names neither
  place nor date); every satellite's sub-satellite point in its slot; I01
  (clocks failed 2016) sends only idle subframes ("no navigation data
  (idle)"); no spoofing alarm (18 one-off second-signal findings on this
  quantised recording, none confirmed - before: six PRNs, "SPOOFING LIKELY").
- GPS: the regression 12 / 12 identical with `irn=0`; with NavIC on only the
  "Signals" fact / the generic "Fix: none yet" text and one more search in the
  Tokyo scene (NVS-01's slot is up there) - GPS's first fixes, satellites and
  bearings as before (NavIC L1's list exists only after the fix).
- CPU (five antennas, 60 s): six NavIC L5 satellites 9.0 % of real time; GPS +
  NVS-01 on L1 8.6 % against 8.4 % without NavIC.

### All systems in one build (2026-10-23)

Each system's tests above ran on its own branch; the merged plugin re-ran
them (`.tmp` suites, the same scenes and recordings):

- GLONASS 8 / 8 and BeiDou B1I 8 / 8 tests identical to their branches
  (outputs compared line by line, timing lines dropped).
- QZSS (with `bds=0`, as its branch had no BeiDou): 10 / 13 identical; the
  QZSS sky now has 11 satellites in the fix (9 on the branch), the CW / noise
  scenes 8 (7); the QZSS-only spoofer is flagged at 13 s (3 s on the branch -
  that came from a false second signal of the genuine GPS G05, which the
  merged second-signal rules reject; the genuine J03's second signal is
  found); the QZSS-only sky knows the leap seconds (BeiDou's UTC page handling
  takes QZSS's too). With every system on (B1C searched too) the QZSS-only
  sky's fix comes at 53 s with 4 satellites (29 s / 5), and the scene with
  L1C orbits 2 km off reaches "suspicious" only (SPOOFING LIKELY with
  `bds=0`, as on the branch) - the search budget shared with B1C.
- SBAS (with the other systems off): 17 / 18 identical; the GEO spoofer is
  flagged at 49 s as on the branch with 2 of the 3 GEOs named (B1I's
  stronger-satellite slot rule shifts the acquisition), score 3, the fix 10
  satellites (9). With every system on: the all-PRN spoofer at 3 s (5), the
  GEO spoofer at 23 s (49); the ION recording's GEOs 26-28 messages (31) - L1C
  and QZSS (searched in Europe too: no region gating) share the budget.
- BeiDou B1C (with `qzss=0 l1c=0`): clean / CW / noise / no-genuine spoofer /
  SIF identical; the +3 dB spoofer at 52 s (53), the all-system spoofer at 43 s
  (41 - GLONASS's rule that voids a second signal found next to a gap, at the
  spoofer's onset), the weak sky's C07 at 308.8 s (280 - B1I's slot rule keeps
  searching for stronger BeiDou satellites; the same satellites found). With
  QZSS + L1C on as well (NZ): the clean sky 10 satellites in the fix (12), the
  no-genuine spoofer at 40 s (36).
- NavIC: 5 of 11 identical (L5 sky, spoofer, noise jammer, 33 dB-Hz, DME);
  the CW jammer and the real recordings with fewer one-off "searched again"
  second-signal checks; the 31 dB-Hz sky's fix 5 m (7); NVS-01 on L1 found at
  26.3 s (24.4), its L1 ephemeris at 57.1 s, in the fix, NavIC - GPS +0.7 ns,
  bearing 60.1.
- False locks, with the carrier refine before the pull-in switched off in
  every build (so false locks happen; 8 NavIC L5 scenes at 37 dB-Hz + 8 B1C
  scenes, one antenna): the separate watchdogs before 19 moves, 104
  ephemerides, 16 fixes; the one watchdog the same 19 moves (NavIC at the same
  instants, B1C 0.5 s later), 104, 16; with the refine on nothing fires (113
  ephemerides) in either.
- SBAS GEOs at `cpu` High: the channel array held 16 slots, GEO slots
  included - several systems filled them and left the GEOs none (the
  every-system sky below: 16 tracked, 0 SBAS). It holds 16 + 3 now: 18
  tracked there, the 2 GEOs among them; nothing changes at `cpu` Low /
  Normal (every suite identical).
- GPS regression (the 12 stored scenes, every other system off, SBAS as the
  baseline searched it): 11 / 12 identical - the spoofer scene's S128 row
  gains its SBAS decoder's two detail lines. With every system on (the
  default) see *After the merged build's verification* below.
- CPU (an every-system Auckland L1 sky: 8 GPS, 6 BeiDou B1C, 2 QZSS, 2 SBAS,
  NVS-01, L1C on the GPS III / QZSS satellites; 5 antennas, 60 s, process CPU
  of the offline decoder on this PC): every system on, `cpu` Normal, 12.2-14.0
  % of real time (14 tracked: 6 GPS, 2 SBAS, 3 BeiDou, 2 QZSS, 1 NavIC;
  tracking 2.2 s, search 1.6-1.9 s per 60 s); GPS only 8.2-8.7 % (8 GPS;
  tracking 0.8-0.95 s, search 0.5-0.8 s); GPS + SBAS 8.7-9.3 % (10); every
  system at `cpu` High 19.1 % (18 tracked: 8 GPS, 2 SBAS, 5 BeiDou, 2 QZSS, 1
  NavIC; search 4.6 s). About 1.5x GPS-only at Normal, 2.2x at High; a
  Raspberry Pi 5 core is ~3-4x slower.

### After the merged build's verification (2026-10-23)

An independent verification of the merged build found what the merge broke
or made worse; fixed (each test against the merged build before the fixes,
the same scenes):

- GPS's cold start with every system on (the default): GPS's list keeps the
  GPS receiver's whole search budget (it got 2 / 5.25 of it beside B1C, QZSS
  and L1C, searched at 47 N 8 E where none are in view), and GPS / QZSS C/A
  are refined before the pull-in and watched for false locks whenever other
  lists are searched (*False locks*). Ten one-antenna GPS skies (47 N, 30 s):
  satellites found within 3 s 52 (before 40; GPS alone 53), ephemerides by 30
  s 52 (39; 50), fixes at 22 s 9 of 10 (6; 8). 26 weak one-antenna skies
  (31-33 dB-Hz, 90 s): fixed 26 (22), median 46 s (61; GPS alone 26, 49.5 s).
  The regression sky: 9 satellites with an ephemeris (7; GPS alone 9). C/A
  channels held 50 Hz off for good in 16 multi-system runs: 0 of 194 (6 of
  197 - J07 at 43 dB-Hz 53 Hz off its own L1S, G32, J02, G29, G31). The
  one-antenna weak regression scene (75 s) still has no fix with every
  system on: G27 (31 dB-Hz) misses its one 8 x 4 ms search at 8.5 s (GPS
  alone found it in its search at 8.2 s), and the deep pass (~100 s over the
  PRNs) doesn't come back to it within the scene
- A false "SPOOFING LIKELY" on a clean sky in Tokyo: QZS-3's J07 + S129 (127
  E) and S137 + NVS-01 (129.7 E), 3 deg apart, read as one transmitter while
  NVS-01's orbit wasn't decoded yet (the group's pairs were only checked
  against the sky from its seed). Members within 25 deg of each other count
  as one direction now: no alarm (`cpu` Normal and High), I10 in the fix;
  at High 16 satellites in the fix (13) and 18 / 18 ephemerides (16). The
  spoofer scenes flag as before (one direction at 5 s with nothing genuine)
- "Two signals of one PRN" from the satellites' summed cross-correlations on
  clean data (the real ION recording's G21 at 21 s, Tokyo's G03 at 108 s,
  the QZSS sky's G25): a second signal counts beside other lists only when
  the search right after finds it again (NavIC's rule, every signal now; a
  10 ms code's frequency within 2 / T). Gone; spoofers flag 0-8 s later -
  BeiDou +3 dB 59 s (53), every system 44 s (41) / 5 s (3), GPS-only +6 dB
  38 s (33), GLONASS / B1I spoofers' second signal 8 s (6, one direction at 5
  s as before); the QZSS-only spoofer at 21 s - its 6 s before came from a
  false second signal of the genuine G12
- SBAS GEOs at `cpu` High: with every slot busy (16 + 3) a ranging satellite
  took a GEO's slot (Tokyo, 3 GEOs + 20 satellites: 0 SBAS and 19 ranging -
  over the 16). Now 3 SBAS + 16 ranging; the ION recording's GEOs found at
  7.3-8.9 s (11.6-14.2), S120 31 messages (26)
- Slots shared over the systems in view: 8 GPS + 8 B1C at 47 N gave 8 + 4
  (QZSS and NavIC counted); 6 + 6 now. The B1C clean sky (NZ) 12 in the fix
  (11), its SIF scene 11 (10); the SBAS clean sky 10 (9). A non-ranging
  signal (L1S / L1C) that gave its slot to a newly found satellite is
  searched again first for 4 s (a false alarm at 26 dB-Hz lost 0.5 s later
  took J02's L1S for good)
- A spoofed system stays out of a fix of several: two or more of its PRNs
  with a second signal -> "GPS left out of the fix: two signals of several of
  its PRNs" (a GPS-only spoofer at +6 dB beside the genuine signals: before
  every GPS satellite stayed in, residuals 13 m rms, the height 65 m off; now
  BeiDou + QZSS + NavIC, 6 satellites, HDOP 9.7, 26 m; BeiDou +3 dB: BeiDou
  left out, GPS's fix 1 m)
- QZSS L1S channels get SBAS's no-message drop (a C/A cross-correlation
  tracked at ~27 dB-Hz without messages)
- GPS regression with the other systems off: 12 / 12 identical to the merged
  build before these fixes (GPS + SBAS alone keep the GPS receiver's code
  paths). Every system's suite (82 tests): 33 identical, the rest as above -
  QZSS's sky 10 in the fix (9), its gps=0 sky a fix at 47 s with 5 (53 s, 4);
  NavIC's L5 tests identical
- CPU (the every-system Auckland sky, 120 s, 5 antennas, this PC): Normal
  11.0 % of real time (10.8-10.9), High 17.3-17.4 % (16.8-17.2), GPS only 7.5
  % (unchanged)

### Detection across systems and signals (2026-10-23)

Generator scenes (`tools/gnss_gen.cpp`), Tokyo unless said, 5 antennas
(UCA 0.08 m) unless said, the station's location given, CPU High (16
channels). The sky of the Tokyo scenes: G05 / G12 / G21 / G29 / G17, E11 /
E12 / E19 / E24, C19 / C20 / C11 / C12 (B1C), J02 / J03 (+ L1S). Spoofers:
`--spoof-north 0` = at the station (only the clock of the copies is off, 3.9
us), else 3 km north + that clock.

| Scene | What it is | Result |
|---|---|---|
| clean sky (75 s) | the sky above | no finding; Galileo - GPS -0 ns, BeiDou - GPS +1 ns against the broadcast 0; own fixes GPS 4 m, Galileo 0 m, BeiDou 14 m from the station, QZSS's 2 within 1 m; QZSS - GPS +1 ns |
| 4 clean constellations (100 s, 3 antennas 5.5 cm, GGTO +25 ns, + L1C) | Tokyo, Auckland, 47 N 8 E, Delhi | no finding of the new checks: Galileo - GPS +23..+25 ns = the broadcast to 2 ns, BeiDou - GPS -2..0 ns, own fixes 0-7 m, code C/A vs L1C within 1-8 ns (the one-direction test's early alarm with 3 antennas: *Limits*, the same at da432b4) |
| BeiDou time faked (1 antenna, 150 s) | BeiDou from a spoofer at the station only | "BeiDou - GPS time -3905 ns off the broadcast BeiDou - GPS offset" at 76 s (BGTO decoded at ~66 s) - suspicious, no other check sees it with one antenna; the fix stays right (BeiDou's own clock) |
| BeiDou taken over (120 s): copies from 45 s, the genuine signals end at 50 s | 1 antenna / 5 antennas | "BeiDou - GPS time stepped -3903 ns at 87 s while the other systems' stayed" (1 antenna; BeiDou's B1C time back from the copies at ~84 s); 5 antennas: one direction at 80 s, BeiDou out of the fix, its step by its own fix -3879 ns at 87 s |
| Galileo faked 3 km north | with / without the station | own fix 3.0 km at 33 s, left out (the fix 4 m); "Galileo - GPS time -3904 ns off the broadcast GGTO" at 55 s. Without the station: "GPS's and Galileo's own fixes 3.0 km apart" at 35 s (weight 2), "Galileo's own fix is 3.0 km from the other systems' fixes (GPS's, BeiDou's agreeing)" at 51 s once BeiDou had 4 |
| QZSS time faked (QZSS shares GPS's clock) | QZSS from a spoofer at the station | "QZSS time +2298 ns off GPS time ... (left out of the fix)" at 37 s, out at 38 s (+3903 ns once out); no false step of the others (their history restarted when GPS's clock group changed) |
| GPS + QZSS + L1C (60 s) | clean | 8 satellites on two signals: code within 5 ns, Doppler within 0.0 Hz, signatures 1.00 alike |
| QZSS C/A faked, its L1C genuine (+6 dB, 3 km) | `--spoof-sys QZSS --spoof-no-add` | J02 / J03 / J07: "its L1C and its C/A are not one transmitter's (code +725 ns / +10.01 us / +10.34 us apart)" at 18 / 20 / 22 s - before the fix; at the first fix (29 s) QZSS's 3 ranges 1.9 km apart: left out, the first fix right (it was 6 km under the ground before the first-fix rule) |
| QZSS C/A only, no genuine signal (130 s, 3 antennas) | `--spoof-no-add --no-genuine` | "J02 / J03 / J07: no L1C though its C/A is at 49-50 dB-Hz (every QZSS satellite sends L1C) and L1C comes from G12, G29" at 98 s |
| GLONASS window, 3 satellites (30 s, Auckland) | clean / spoofed 3 km north | no fix (4 needed): the time at the station from 3, residuals 5 m rms; spoofed: "R09's range 1827 m short against the other GLONASS satellites' at the station's location" at 16 s (+ one direction at 14 s) |
| GLONASS taken over at 20 s (45 s) | the spoofer at the station, +3 dB | "GLONASS time jumped -3906 ns between seconds (at the station's location, no fix)" at 37 s; one direction at 41 s |
| NavIC L5, 3 satellites (45 s, India) | clean / spoofed | residuals 4 m rms / "I05's range 1392 m long ..." at 30 s |
| BeiDou B1I, 3 satellites (50 s, Auckland) | clean / spoofed | residuals 2 m rms / "C19's range 2.4 km short ..." at 38 s |
| 2 GPS + 2 Galileo (100 s, 47 N 8 E) | clean / GGTO broadcast +800 ns while the signals say 0 | no fix (5 needed): the time at the station, residuals 3 m, Galileo - GPS +7 ns / "Galileo - GPS time -790 ns off the broadcast GGTO" at 60 s, without a fix |
| CW at +1.0 MHz (on the BOC(1,1) lobes), J/N +20 dB from 15 s | anti-jam off / on | "⚠ JAMMED: CW, J/N +20.0 dB, C/N0 down most on BeiDou B1C 16.9 dB, Galileo 11.8 dB (the others' up to 8.7 dB)" - since the fixes below "... down most on Galileo 11.8 dB (the others' up to 8.7 dB)" (one B1C satellite: not named); anti-jam on: the line notched, every system 0.4-1.1 dB |
| GLONASS window + CW 40 kHz above k = +1's carrier, +25 dB | Auckland | "⚠ JAMMING in the GLONASS window k -2..+1: CW, J/N +25.1 dB (CW on GLONASS k=+1)" at 3 s, the fix at 14 s |

The GPS regression with the other systems off (gal / bds / qzss / irn / l1c
= 0, SBAS on): identical to `reg_base_final` (the pull-in refine's run) at
every commit; with the defaults (every system searched): the same results,
texts only - the jamming events name the L1 band's systems and the fact "C/N0
per system" is there. Self-tests 0 failed; Linux / Windows compile checks
pass; the generator without the new options writes byte-identical scenes.

### Real recordings (2026-10-23)

Real signals, each turned into 2.4 MHz complex samples for the offline host
(one antenna); the truth from the day's broadcast ephemerides (RINEX from WHU
/ ESA GSSC, read by an independent script written from the ICDs - nothing of
the plugin's) and the known or independently solved receiver position. **No
recording is in the repository** - those without a licence may not be
redistributed, the CC-BY ones are credited here.

| Recording | Provenance / terms | Result |
|---|---|---|
| ION GNSS SDR sample, RTL-SDR L1, 60 s (2017-09-10 22:56 UTC, 52.18 N 4.49 E) | sdr.ion.org, the standard's RTL_SDR/RTLSDR_Bands-L1 sample; no data licence | 10 GPS + 5 Galileo ephemerides at `cpu` High (11 GPS + 1 Galileo at Normal: 12 slots) = the RINEX; Dopplers within 0.2 Hz; Galileo transmit times within +-3 m at the true position (an independent Galileo-only fix 7.5 m off); the fix 2.4 m horizontal; no finding. G28 (49 dB-Hz) kept now - it was dropped for a "J07" never in view there - the fix 9 satellites at the end (8) |
| Pocket SDR E1, 30 s (2022-01-14 00:55, 35.87 N 138.39 E) | gpspp.sakura.ne.jp/pocketsdr (MAX2771, 2 bit, 24 MS/s); no licence stated | GPS / QZSS ephemerides = the RINEX (J04's health 126 = 62 + the alert flag: kept out); Galileo within +-0.8 m, Galileo - GPS -2.8 ns (GGTO -0.06 ns); OSNMA's cold start takes the time of a GPS / QZSS-only fix now ("no receiver time" before). The "C/N0 down" fact at its end (final_critic item 6, taken for the last partial block) is the recording's: its samples slip ~2 at 29.715 s (G12's C/A code phase 724 -> 722 samples within 10 ms, an independent numpy correlation, `.tmp\zen\tailphase.py` of the job), every channel loses lock (the BOC side-peak events at 29.76 / 29.82 s) and the last evaluation (30.0 s) shows it - with `--seconds 29.9955` it ends at 29.0 s without; C/N0 is updated only per whole code period (no partial-block path), so nothing changed |
| Pocket SDR 8-band, the first 150 s of 300 s (2025-03-27 02:48, 35.93 N 138.43 E) | as above (16 MS/s RAW32, unpacked by Pocket SDR's documented rule); no licence stated | L1: 9 GPS + 4 Galileo ephemerides = the RINEX, B1C orbits = the D1 ones within 0.03-0.14 m, NVS-01's NavIC L1 orbit = its L5 record within 0.4 m (the first check of NavIC L1 on air), Galileo within +-0.4 m, the fix 2.6 m; QZSS page 55 = the SV configuration (was shown as text "))abbboobooo???"). B1I: 11 D1 / D2 ephemerides (the GEOs too) = the RINEX, a BeiDou-only fix 4 m; "C58 below the horizon (-43 deg)" -> SPOOFING LIKELY and "levels together (r 0.75)" gone. GLONASS: five windows, 6 satellites' ephemerides exact, residuals +-6 m, their combined fix 5.3 m. NavIC L5: I10 = the RINEX; I05 / I07 (SF4 only, Alert set): no "subframe order" finding now |
| NavIC L5, 113 s (2019-05-08 04:26) | Zenodo 10.5281/zenodo.5699785, A. Dey (BITS Pilani K.K. Birla Goa Campus), CC-BY-4.0 | 7 ephemerides = the RINEX (BRDM00DLR_R); the fix within 3 m of an independent NavIC-only solution; the real CW line at +3 kHz seen at J/N -8.5 dB; unchanged |
| CTTC, 100 s (2013-04-04, 41.27 N 1.99 E) | GNSS-SDR's sample on SourceForge (USRP1, 4 MS/s); terms not stated | 9 GPS ephemerides = the RINEX; the Galileo IOV satellites decoded UNHEALTHY as in the RINEX, within +-7 m; dated 2013-04-04 (week 1734 from Galileo's GST week) - it said 2032 (week 2758); the leap seconds no longer 35 from an unhealthy IOV satellite (UTC 19 s off) - "assumed" (2 s) until a second source agrees |
| Galmon OSNMA page logs (Madrid E1-B pages): December 2023 (684 k pages) and July 2025 (7 days, 1.86 M) | Zenodo 10532634 / 15869591, CC-BY-4.0 | through the plugin's I/NAV decoder + OSNMA engine: July 2025 - a live DSM-PKR verified with the compiled-in root, 142 DSM-KROOTs, 16,532 TESLA keys, 306,756 tags, none failed, the chain renewal followed, no finding (the 60 s without OSNMA on any satellite: under the 5 sub-frames). December 2023 (under the tree before 2024-01-15): a fact "Merkle tree not in osnma_root" (a weight-3 finding 40,000 times before); with that root passed: the public-key revocation exercise followed (PKID 2), DSM-KROOT failures 12 -> 0 (blocks of earlier broadcasts mixed in). Its 11 tag failures (19 with the engine fed directly), all at MACK tag position 5, were the station's log: word type 16 is sent twice in a sub-frame (ICD 2.1 Table 38: pages 8 and 15, at T + 15 and T + 29) and names no time, and the station stamped both copies T + 15 - so page 15 itself, with its own valid CRC, was filed as page 8 (its OSNMA field: the HKROOT byte, the TESLA key's bits 112-127, 16 padding zeros; in all 180 such fields whose key is known, those 16 bits are the key's), and the converter kept that copy; page 15 is missing from the log almost always (the raw December 2023 records: 0 word-type-16 records at page 15, 83,887 at page 8; July 2025's at both - the logger fixed by then). An independent verifier written from the ICD (Python) failed the same 28 tags on the log as converted, 0 of 37,338 with those copies left out; OSNMAlib (EUPL, run as a tool) 88 failed -> 0 of 87,497. Those fields put back in the last page they belong to complete the keys: 120,632 tags (verifier) / 111,245 (plugin) / 122,432 (OSNMAlib), none failed, every key hashing into the chain, the plugin 6-7 satellites authenticated - and no finding (with the log's gaps alone "OSNMA absent" fired for hours: no complete key - now gated on keys arriving, or on fields withheld on received pages: the December 2023 set has at most 4 such sub-frames in 5 min, July 2025 8 of 39). The revoked chain's last MACK (TOW 305970, NMAS Don't use, CID 0 -> 1): its tags verify with the next chain's key, its MACSEQ doesn't (verifier and plugin alike; OSNMAlib checks nothing under Don't use) - a note |
| GATEMAN chirp, added to the 2025 L1 sky from 60 s | Zenodo 2654322, CC-BY-4.0 (a 10 MHz chirp from a vector signal transceiver, 20 MS/s) | "swept (chirp), J/N +10.3 / +20.1 dB" at 61 s, its end at 123 s; at +10 dB the fix kept and no finding - "SPOOFING LIKELY (score 4)" at 122 s before (SBAS / L1S CRC failures judged against the Es/N0 after the jammer, levels together) |

The Galileo transmit time is right on all four recordings with Galileo, which
settles the bladeGPS question (*Galileo*, *Tests*). A replayed-signal case
(the 2017 recording added at +6 dB to the 2025 sky, da432b4) gave "E07 below
the horizon" and "Galileo transmit times -273,234 s off GPS's" -> SPOOFING
LIKELY at 94 s, a second signal of G08 at 116 s, the fix kept.

### After the detection verification (2026-10-23)

An independent verification of the checks across systems (the matrix below,
5 antennas, UCA 0.08 m; the spoofer 6 dB over the genuine, 3 km north, clock
+3.9 us, from t = 0) and the real recordings above found what got fixed here:

- F1: the station height was taken from any fix - a GPS-spoofed compromise
  fix (616 m rms, h 2358 m) made genuine QZSS's 2 ranges "disagree by 376 m"
  (weight 3) and left QZSS out. Now only good fixes' heights (median); the
  same scene: no QZSS finding
- F2: QZSS's time was judged by GPS time while GPS itself was the faked
  system ("QZSS time -1110 ns off GPS"). Now skipped then, and GPS named:
  "GPS time +1417 ns off QZSS time ... while QZSS's satellites agree at the
  station's location"
- F3: with too few satellites for a fix the height was 0 m: clean
  2-satellite GLONASS at 3600 m "disagree by 2.9 km", NavIC at 4300 m "time
  jumped -3464 ns" -> SPOOFING LIKELY. Now a free height in -500..9000 m and
  the jump per satellite: none (residuals 0-1 m; a 3-satellite GLONASS
  window at 3600 m: 1 m, 326 m before); spoofed few-satellite scenes still
  flagged (GLONASS 865 m, NavIC 1070 m, B1I 1624 m off; the GLONASS takeover
  -3908 ns at 37 s). The joint fit across systems also removed a -29 ns bias
  in "Galileo - GPS" of the 2 + 2 scene (now +0 ns; the +800 ns GGTO case
  -800 ns)
- F4: "(left out of the fix)" said while the system couldn't be: now "(it
  can't be left out of the fix: too few satellites of the other systems)";
  QZSS named whenever it is out
- F5 / F6: one satellite's fade named a system, and wideband noise "C/N0 down
  most on BeiDou B1C 4.6 dB" - see *Jamming detection*. (The BOC-lobe CW
  scene's lone B1C satellite was then not named: "C/N0 down most on Galileo
  11.8 dB"; wanting EVERY satellite of a system down there named none. Since
  the spectral-evidence rule it is again: "BeiDou B1C 16.9 dB, Galileo 11.8
  dB")
- P1: a false QZSS frame sync -> "transmit time jumped -259444 s" -> a replay
  finding on a clean sky: gone (frame sync + jump confirmation, *Spoofing
  checks*)
- P2: no L1C channel in any rich L1 sky: the second-signal slot (*Every
  check, every system*) - the clean L1 sky: "1 satellite on two signals: one
  transmitter's (code within 5 ns ...)"; the slot rotates J02-L1S -> G25-L1C
  -> J02-L1C. B1C at `cpu` Normal: *Limits*
- At the first fix a 2-3 satellite system whose ranges no height explains is
  left out at once: with the free height, the QZSS C/A spoofer's 3 km (beside
  genuine L1C) left a spread of 565 m, under the 1500 m the at-once rule asked
  for at 0 m - the first fix would have been 6 km under the ground again; it
  is right (QZSS out at 29 s). Without the station's location the reference
  is the position two other systems' own fixes agree on, its height measured
  by them: the 1x limit there too (it asked 5x, as for a station height taken
  from earlier fixes - final_critic item 5). In the scenes at hand the first
  fix always came before two systems had fixes of their own (the QZSS spoofer
  without a station at Normal / High, the clean Tokyo sky): no output changed

The matrix with the final build (the first finding of each kind, s; LIKELY =
the "SPOOFING LIKELY" event; L1 = Tokyo, 18 satellites: GPS 6, Galileo 4,
B1C 4, QZSS 2 (+ L1S, L1C), SBAS 2; `def` = `cpu` Normal, `cpu2` = High; B1I /
GLONASS (k -2..+1) Auckland, NavIC L5 20 N 78 E, 60 s):

| System | Clean, 10-min loop | Spoofer beside the genuine (5 antennas) | Without the genuine | 1 antenna |
|---|---|---|---|---|
| GPS | none | def: one direction 5 s (LIKELY), second signal 8 s, GPS's own fix 3.0 km at the first fix (33 s, "can't be left out": Galileo has 2 ephemerides), "GPS time +1417 ns off QZSS time" 48 s, GPS out 52 s - genuine QZSS untouched; cpu2: 5 s, the first fix right (32 s), GPS out 33 s | (= the all-GPS spoofer) | def: second signal 8 s, LIKELY 13 s, own fix 33 s, GPS out 52 s; cpu2: LIKELY 16 s, out 33 s |
| Galileo | none | def: "E03 and E07 ranges disagree by 2.4 km at the station" 24 s (LIKELY), Galileo out AT the first fix (33 s, its 2 satellites 1201 m apart), one direction 42 s, GGTO -3902 ns 61 s; cpu2: one direction 18 s, own fix 3.0 km 35 s, GGTO 47 s | def: LIKELY 32 s, out at the first fix; cpu2: 18 s | time only (+2 us): GGTO -1998 ns 47 s ("suspicious"; with the array: one direction 18-42 s) |
| BeiDou B1C | none | def: not tracked (*Limits*) - the audit finds C23 / C25 / C32 / C37 at 40-56 s, one direction 61 s (LIKELY; nothing before the audit); Low (180 s): the audit's one direction 97 s; cpu2: one direction + second signal 29 s (LIKELY), 2 satellites 973 m 43 s, BGTO -3910 ns 68 s | def: the audit's one direction 63 s (LIKELY; nothing before); cpu2: 29 s, BGTO 68 s | position only (2.5 km), cpu2: RAIM 41 s, own fix 2.5 km 43 s (LIKELY); def: not tracked |
| QZSS | none | def: second signal 23 s, RAIM 33 s (LIKELY), QZSS time +6434 ns 35 s, out 36 s; cpu2: 13 s (LIKELY 21 s), out 33 s | def: RAIM 33 s, LIKELY 35 s; cpu2: out + LIKELY 35 s | def: second signal 21 s, LIKELY 39 s, out 41 s; cpu2: LIKELY 18 s |
| SBAS | none | GEO direction vs MT9 44 s (LIKELY) | 44 s | (needs the array) |
| BeiDou B1I | none | one direction 5 s (LIKELY), second signal 6 s, the fix 3.0 km 23 s | 5 s, 23 s | second signal 6 s (LIKELY), 23 s |
| GLONASS | none | one direction 5 s (LIKELY), second signal 8 s, 16 s | 5 s, 16 s | 8 s, LIKELY 16 s |
| NavIC L5 | none | one direction 5 s (LIKELY), second signal 8 s, 30 s | 5 s, 30 s | 8 s (LIKELY), 30 s |

Every L1 system faked: one direction 5 s (LIKELY), the fix 3.0 km off, no
system singled out. Jammers (from 30 / 25 s): every band's CW (+25 dB) and
wideband noise (+15 dB) at onset + 1 s with the right kind, J/N and bearing
(120.0 / 200.0 deg), "CW on GLONASS k=-1"; no spoofing finding, no system
named under the noise. Few satellites, clean: GLONASS 3 at +-2 ppm and NavIC 3
at +2 ppm 1 m residuals and the oscillator to 0.001 ppm; 2 GLONASS at 3600 m
and 2 NavIC at 4300 m nothing (false findings before). The loops (L1 630 s,
the others 600 s): no finding; after the L1 loop's seams the fix was gone ~4
s longer than before at 5 of 6 seams ("No fix" 10 s after the seam) - a lone
satellite of a system took the free slot while a ranging one waited to be
found again; the clock-group rule (*Channels*) leaves 1 (B1I / NavIC had such
gaps before). The OSNMA forged-
tag scene: LIKELY at 191 s as before (since 3945455 a failed tag weighs 3:
LIKELY at the first one - the playback entry `gnss-gal-osnma-forgery` 131 s). Real recordings: above. The GPS
regression with the other systems off = `reg_base_final` (12 / 12); with the
defaults only the "profile: N searches" line (1-3 fewer: the region gating);
self-tests 0 failed; Linux / Windows compile checks pass.

### After the adversarial verification (2026-10-23)

An adversarial verification of the five commits before (264e007..f3f4d94:
OSNMA on genuine data, the audit, the forgery playback, the zenith rule,
the critic's leftovers) - attacks, strong satellites, jammers with anti-jam
off - found what got fixed here; everything with the final build, 5
antennas UCA 0.08 m unless said:

- Withholding OSNMA (new in 3945455): the "absent" sign needed TESLA keys
  arriving, so a spoofer zeroing the last page's OSNMA field on every
  satellite (the key's last bits, the DSM's last byte) silenced it for good -
  264e007 had raised it from +6 to +56 min, then "stale" (no DSM-KROOT)
  stopped it. Now a received page with a zero field counts as withheld, not
  lost, and withheld fields keep the sign (and override "stale"): the July
  2025 pages attacked from 8 h on - sign from +6 min to the end, 5.9 h
  (*Tests (Galileo)*); the genuine sets, the 18 test vectors (36 outputs
  identical to before) and the forgeries: unchanged
- A strong GPS satellite's cross-correlation as QZSS (Auckland, G05 57
  dB-Hz): J01 at +80 Hz of G05's line, moved onto it by the watchdog after
  the acquisition's check, decoded G05's data - SPOOFING LIKELY at 69 s at
  `cpu` Normal ("QZSS time -98 us off GPS"). Now dropped 0.5 s after the
  move, with the data checks as backstops (*False locks*): "suspicious" only
  (the 3 satellites over 53 dB-Hz) at every `cpu`; the Tokyo strong sky as
  before
- A pulsed jammer (+24 dB J/N, anti-jam off) acquired as satellites that
  don't exist, all from the jammer's direction: "G16, S128, S130, S149, J05
  ... arrive from ONE direction" - SPOOFING LIKELY at 45-58 s in both pulse
  scenes at Low / Normal / High (264e007 too). Satellites first tracked under
  a jammer (J/N >= +6 dB) now count only once their data decodes, and get no
  second-signal finding until then (*Spoofing checks*): no finding in any of
  the 7 runs; anti-jam on as before (none)
- The zenith rule judged nothing before a satellite's direction was known:
  G14 at 75° (placed sky) and J02 at 75° (Tokyo) were published 170° wrong
  for 20-21 s. Now held while in phase on every antenna (*Near the zenith*):
  never published; the regression's 10 s scenes lost exactly their
  satellites above 66°, whose bearings were 160-185° off. `zenith_of` now
  every 1° of azimuth: 4 x 0.08 m 12 -> 10° (an independent numpy model: 10);
  the 2-antenna line stays 10° - the model's 14° took every grid point within
  0.1 % of the maximum for a peak, on a line's flat endfire pattern (the
  MUSIC peak there is el off: at el 12° 12° off)
- Documented, not changed: what the audit misses (a spoofer at the genuine
  signals' power: one copy per PRN; B1C at Low 97 s), its cold-start CPU at
  Low (+26 %) - *Spoofing checks* (the audit); the Galmon root cause's wording
  (word type 16, sent in pages 8 and 15, names no time: page 15 filed as page
  8 - *Real recordings*)

Re-run with the final build: the whole detection matrix above (every cell's
first findings as before - L1 spoofers, takeover, equal-power spoofers, the
clean sky at Low / Normal / High, its 630 s loop with the same "No fix"
counts and search counts, without a station, every L1 jammer incl. anti-jam
off, the BOC-lobe CW, GLONASS / B1I / NavIC L5 clean and spoofed); the OSNMA
generator scenes (the clean sky authenticated, every forgery LIKELY, `strip`
nothing - as before); the real recordings; the GPS regression with the other
systems off = `reg_base_final` in 7 of 12 scenes, the other 5 only by the
satellites above the zenith limit no longer published (with the defaults the
same 5 against the build before); self-tests 0 failed; Linux / Windows
compile checks pass.

### End to end through kraken_doa (2026-10-23, again 2026-10-24)

Every entry of `tools/testsignals.json` generated by `PLAYBACK_GEN` and played
by `PLAYBACK_START` over the WebSocket of a TEST kraken_doa (ports
4707x-4709x, nothing on its data port, its own folder and settings, the
plugins of this tree, below-normal priority beside the live stack; station
Auckland), each expect row checked every second as the page's Check does,
the settings file compared after every Stop (harness `.tmp\ktest\t_gnss.py`
of the job scratch). The first pass (2026-10-23, 21 entries) found four
things, fixed: the B1I sky had no fix through the pipeline (its D1 subframe 1
came before the decoder's start - *Debug playback*), the GLONASS CW talker's
name, the QZSS spoofer's `Spoofer` row (two QZSS satellites: no one-direction
group), and a missing "⚠ JAMMING" event in 1 of 2 runs of the GLONASS CW
entry (*Jamming detection*); then 121 / 121.

Again after the zenith rule, the audit and the cross-correlation / jammer /
OSNMA fixes (264e007..19ce8cf), plugin and generator rebuilt, every one of
the 22 entries generated fresh. The harness now keeps the DF list as the
page does (`rdfOnStatus`: a full push replaces it, a partial one merges) - it
had kept every talker it ever saw, so one kraken_doa had forgotten (the
zenith rule's `talker_forget`) still passed; the 2026-10-23 run re-checked
that way: 121 / 121 still. The re-run: 124 / 125 - `gnss-qzss-spoofer`'s
"J02 @ 300" failed from ~30 s on. Its scene has four genuine satellites, so
the array is never fitted and the zenith rule's default holds a satellite
above 70° (*Near the zenith*); J02 sat at exactly 70° and crossed it when
its (the spoofer's) ephemeris came at ~29 s. Intended - without the fit the
plugin can't tell that the copy comes from the horizon -, so the entry puts
J02 at 60° (7 / 7 in three runs, two of 100 s). And `gnss-gal-osnma-forgery`
passed, but its OSNMA verdict came at 131 s in one run and 192 s in the
next, 8 s before its 200 s seam (after it OSNMA can't judge): the DSM blocks
come once per DSM cycle (3 sub-frames, 90 s, with 7 satellites), and a
satellite found late (E08 at 27 s instead of 9 s) misses those of the first
sub-frames - the entry is 260 s now (132 / 162 s in two runs). With them:

| entry | rows | all passed by | largest bearing error |
|---|---|---|---|
| gnss-open-sky | 9 / 9 | 23 s | 0.1° |
| gnss-sbas-sky | 7 / 7 | 22 s | 0.3° |
| gnss-sbas-spoofer | 5 / 5 | 13 s | 0.3° |
| gnss-sbas-geo-spoofer | 2 / 2 | 32 s | 0.0° |
| gnss-cw-jammer | 5 / 5 | 10 s | 0.3° |
| gnss-chirp-jammer | 5 / 5 | 15 s | 3.2° (G29 near the swept jammer's beam, *Limits*; for one second at 16 s over the 5° tolerance) |
| gnss-spoofer | 5 / 5 | 24 s | 4.3° (the faked G05, expected at the spoofer's 300) |
| gnss-glo-open-sky | 5 / 5 | 15 s | 0.2° |
| gnss-glo-cw-jammer | 5 / 5 | 13 s | 0.2° |
| gnss-glo-spoofer | 5 / 5 | 17 s | 0.4° |
| gnss-bds-b1i-sky | 7 / 7 | 23 s | 0.2° |
| gnss-bds-b1i-spoofer | 5 / 5 | 25 s | 0.0° |
| gnss-qzss-sky | 6 / 6 | 69 s (CNAV-2) | 0.1° |
| gnss-qzss-spoofer | 7 / 7 | 29 s | 0.5° |
| gnss-b1c-sky | 8 / 8 | 31 s | 0.1° |
| gnss-b1c-spoofer | 7 / 7 | 20 s | 0.1° |
| gnss-navic-l5-sky | 6 / 6 | 58 s (its first fix after the first seam; 28 s in the run before) | 0.1° |
| gnss-navic-l5-spoofer | 4 / 4 | 7 s | 0.1° |
| gnss-navic-l1-nvs01 | 6 / 6 | 58 s | 0.2° |
| gnss-gal-osnma-sky | 8 / 8 | 161 s (OSNMA authenticated) | 0.3° |
| gnss-gal-spoofer | 4 / 4 | 25 s | 0.7° |
| gnss-gal-osnma-forgery | 4 / 4 | 132 / 162 s (two runs: OSNMA authenticated, TAG FAILED, SPOOFING LIKELY) | - (no bearing rows) |

125 / 125 rows; doa_settings.json byte-identical after every Stop; no
refusal notice, one plugin start per entry, 0 samples dropped. The DF status
listed every system's satellites (G, E, C - B1I and B1C -, R / Rk, J, I, S)
and the band's `Jammer`, `CW +150 kHz`, `CW on GLONASS k=-1`, `In-band signal`
and `Spoofer`. The zenith rule end to end: the open sky's G14 (75°) and the
QZSS sky's J02 (70°) never got a talker (G14 had one 170° wrong for its first
21 s before), every published satellite of the clean skies within 0.6° of its
scene bearing (I06 at 65° on L5: 0.1°); the forgery entry's two-antenna ULA
gave E01 / E11 / E17 / E19 / E24 elevation-biased bearings (an azimuth-only
line array) until the array was fitted at ~36 s, then held them back - E08 /
E18, right but for the line's mirror, stayed. (The test kraken_doa ran as
`kraken_e2e_test.exe`: another session's `krakensdr.exe` start-up sweep
stops every process named `kraken_doa.exe` of the user - it ended the first
attempt.) The page (headless Chrome over the DevTools protocol on the test build:
`.tmp\ktest\t_ui_gnss.py`, two live playbacks + every entry's captured rdf /
map messages): every talker's kind (`gnss` / `jammer`, a synthetic DME
station `beacon`), the list sorted by system then number, the second-signal
points (G05-L1C, J02-L1S ...) hidden beside their satellites; Δ pos (DF
bearing - the bearing to the sub-satellite point) within 0.6° on every
system's clean scene below 65° elevation (2.3° on the 3-antenna Galileo
scene), 20-170° on the spoofer scenes' faked satellites; 0 page errors.

### Slots, rows, gaps, CPU (2026-12-16, the roof's real sky)

- **Self-test "slot rules"** (`GNSS_SELFTEST=1`): 1200 skies drawn from the
  envelopes of real ones - the roof (GPS 8-10 at 33-48 dB-Hz, Galileo 6-8 at
  33-52, B1C 6-7 at 33-40, QZSS 2-4, SBAS 3-7 GEOs, now and then an unhealthy
  satellite), a poor sky (5 satellites, 28-40), GPS + SBAS alone, an outage
  (every channel lost, the sky found again), a jammer (half the sky 10 dB down)
  - at 8 / 12 / 16 slots; every satellite found goes through room_for and
  slot_for. Invariants: S1 GEOs never past GEO_SLOTS, the others never past
  max_ch; S2 a ranging satellite found while a slot gives the fix nothing
  (unhealthy, no data time in 60 s, a second signal past its slots) gets one,
  never by dropping a healthy satellite with an ephemeris; S3 an unhealthy one
  takes no one's slot; S4 a GEO never takes a ranging satellite's slot nor the
  correcting GEO's; S5 a satellite given a slot was searched. Mutants it
  catches (each one rule broken): a GEO in a regular slot (S1), an unhealthy
  newcomer taking slots (S3), useless channels kept (S2), the correcting GEO
  replaced (S4), room_for refusing a free GEO / second-signal slot (S5), a GEO
  as a ranging newcomer's victim (S1). S7 (*Probation*): false finds from the
  roof's false-find envelope (31-38 dB-Hz at the search, a PRN not in view,
  up to 3 in a row, each dying some finds later) never cost a proven channel
  its slot, never more than 2 on probation; S8: a find that waited on
  probation, proven (its tracked C/N0 within 3 dB of the search's), takes a
  free slot when there is one (a channel lost meanwhile, now and then) and
  otherwise only a proven channel's or one that gives the fix nothing; S9:
  a false find in a slot nobody contested lives on unproven 8-28 s - the
  probation's clock never releases it, and a later find takes its slot
  before one that gives the fix something; S10: the governor trims to 5
  slots and 40 steps run with no input - every channel that ends says why,
  in the event log when its acquisition was told there; S11: the data
  slots shrink 2 -> 1 - no healthy sender released while a non-sender
  ranging channel stays, no "cpu option" reason, the slots add up.
  Mutants caught: an unproven find evicting directly (S5), the probation pool
  unbounded (S7), a settled channel evicting nobody (S1), settling into an
  unproven channel's slot (S8), probation channels counted as slots in
  settle (S8), an unproven one in a free slot released under 32 dB-Hz (S9),
  no unproven-past-its-time victim (S2), a governor release to the debug
  log alone and every end to the debug log (S10), the data slot's sender
  released, no sender last in the ranking, the old "cpu option" text (S11).
- **Probation on the roof's captures** (one antenna, governor off; before =
  4322aa45, after = probation): the 45 s capture from 20 starts 50 ms apart -
  proven channels evicted for a find that never proved 2 -> 0 (G07 and G14,
  both in the fix, for false J08 / J09), an unproven find's slot held at
  most 7.9 s (before 18 s: a false S120 at 26 dB-Hz), the fix at 45 s 10+
  satellites in 9 of 20 starts (7), HDOP 1.02-1.12 (1.02-1.54) - the starts
  short of 10 lack E08's ephemeris at 45 s (found at 11-13 s in every start:
  its I/NAV pages, not a slot); satellites over 38 dB-Hz acquired within the
  run, n of 20 before / after: E07 19 / 20, E08 19 / 20, E14 19 / 20, E32
  15 / 14, C13 13 / 13, S133 5 / 5, S135 1 / 0, every GPS / QZSS / S122 /
  S130 / S131 / S139 20 / 20; E27 (38 dB-Hz) 9 / 16. The 200 s capture: fix
  14 / 14 at the end, HDOP 0.89 / 0.78, E07 found at 10 s (51 s: a false
  GPS find's "loss" had held newcomers back 20 s), and the slots then filled
  differently - C23 / C28 / E27 of the old end set not acquired (B1C's share
  full: not searched), C06 / C07 / E02 / G02 instead. The 20-minute capture:
  13 / 13 in the fix at 600 s and 1200 s, HDOP 1.33 / 1.41 and 1.34 / 1.26;
  E30 and S133 of the old set not acquired (no slot), E34 48 s later.
  Weak scenes (generator, 28-35 dB-Hz, one antenna) and the gate's weak-GPS
  (5 antennas / one): first fix 40 / 46 / 46 / 46 s before and after.
- **200 s roof capture** (one antenna, cpu Normal, GNSS_GOVERNOR=0): fix 6.7 ->
  9.1 satellites on average (11.6-11.9 from 120 s on; B1C 2.6-3.0 and
  Galileo 2.0 in it, before none / 1.0), HDOP median 1.41 -> 1.16, SBAS rows 7
  -> 3, first fix 24 s both, the fix's distance from the station median 131 ->
  134 m; no satellite of the old fix missing.
- **Time to data** (frame sync to the satellite's time, the rows' first
  "data"), 200 s capture at cpu 0 / 1 / 2: GPS median 8-22 s, max 46 s (35-40
  dB-Hz); Galileo 9-10 s, max 13 s; B1C 20-35 s; QZSS 10-11 s - DEAD_MS (60 s
  without the time = gives the fix nothing) is above every one of them.
- **A Pi's pace** (the roof's 20-minute tap capture through the offline host
  at `--cpu-pace X` = a machine X times slower than this desktop; X = 2 is
  about a Pi 5, which averaged 75 % of a core on unchanged code with five
  tuners and dropped 8 % of its input): before (6dedf041) / after (58dee9e4).

  | X | antennas | input dropped | mass losses | fix (mean) | HDOP (median) | rows without data > 60 s |
  |---|---|---|---|---|---|---|
  | 2 | 1 | 3.0 s / 0 | 0 / 0 | 10.0 / 11.1 | 1.57 / 1.50 | 9 / 0 |
  | 2 | 5 | 56.2 s / 0 (600 s) | 1 / 0 | 6.0 / 10.6 | 3.49 / 1.53 | 42 / 0 |
  | 2.5 | 1 | 91.0 s / 0.6 s | 7 / 0 | 5.0 / 10.8 | 3.56 / 1.45 | 40 / 0 |
  | 2.5 | 5 | 115.9 of 600 s / 0 | 5 / 0 | 1.3 / 9.6 | 2.01 / 1.61 | 46 / 0 |

  The governor at X = 2.5, five antennas: 4 slots shed and 5 given back in
  600 s, none from the fix. With `cpu` 2 (16 slots) at X = 2 it never
  settled at first: 44 slots shed (22 from the fix), 23 given back in 600 s,
  a worse fix than Normal's. With the learnt ceilings, High's searches shed
  only to Normal's budget before its second signals, and no fix satellite
  swapped while the CPU is tight (follow-up, same run, both levels at the
  same time on the busy desktop): from 2 minutes on High 13.8 satellites in
  the fix, HDOP median 1.20, 0 shed from the fix; Normal 11.0, 1.38, 0. The
  Pi itself (3eb6f51f, 20 minutes from a cold start, five tuners): 0.36 M
  samples dropped in the first 200 s and none after (146.5 M before), first
  fix 33 s (218 s), 11-12 satellites from 2 minutes on (8), HDOP 1.1-1.2
  (1.4-1.9). `cpu` 2 on the Pi 5 with one receiving antenna (58dee9e4): 20
  tracked, 15-16 in the fix (6 GPS, 3-4 Galileo, 3 B1C, 3 QZSS), HDOP 1.1,
  1.76 Gcyc/s against ~1.15 at Normal.
- **Spikes and starvation** (`--realtime 1`, the decoder pinned to one core
  with four busy loops on it): a 1.5 s burst every 60 s (a page client
  connecting) - before, 5 bursts cost the fix -1 to -8 satellites, 7-11
  shed from the fix, 0.35-1.75 s of input cut; now 0 shed, -1 at 4 of 5
  bursts (back in 2 s), no input cut. 180 s starved: back to the fix's size
  18 s after the end (30 s with e701805e, 47 s with 58dee9e4 - the summary
  first read the trace's input time as plugin time: "54 s" / "95 s" were
  24 / 48 s of cut input too many); the split: 10 s waiting for 10 s
  without a gap, ~8 s of searches ramping from 40 %, ~10 s from a
  satellite's reacquisition to its next subframe's TOW (its ephemeris is
  kept) - the first two are cut (3 s, searches at once at Normal's full),
  the third bounds it: a satellite rejoins at its next time of week.
- **B1I on the Pi** (58dee9e4, the field's run): first fix 34 s, 10-11
  BeiDou in the fix with the D2 GEOs C01 / C03 / C04 and IGSO C08, HDOP
  0.9-1.0, no "no slot" lines, scatter 4.2 m median - the slot rules hold
  on that band. **G1**: 33-52 dB-Hz, ephemerides in 24 s, 1-3 satellites in
  a window - never a fix; the Fix row says so now (too few satellites, the
  window's 4 frequency channels) instead of "waiting for ephemerides".
- **E30 at High** on the 200 s capture (74 % of the time in the fix before,
  then never found): not the Doppler bound (its two searches passed it),
  not the budget - two pass-0 searches at 12 s / 44 s missed it at ~34
  dB-Hz, and from 40 s on Galileo held its share (4 of 16 over 4 systems)
  while GPS had 7: no slot it could get, so not searched. Before, a GEO gave
  it its slot (GEOs now hold their own). First come first served beyond the
  shares is the rule; at Normal the same rule gave G02's slot (GPS 7 -> 6)
  to a third BeiDou (2 -> 3: one equation more), HDOP 1.41 -> 1.16.
- **Gaps** and the **CPU governor**: *Weak signals* above.

## Limits

### GPS / every system

- **A gain change and a noise-shaped jammer** look alike on one antenna if
  the jammer also costs the satellites less than its J/N should: wideband
  noise with the C/N0 unchanged has the floor's shape, so only the C/N0
  tells them apart (a real noise jammer costs every satellite its share).
  Noise in bursts at random, without a period, on a floor that is itself
  as bursty (the test harness's 0..30 bursts / s), moves the kurtosis no
  more than the floor's own scatter: such a jammer and a gain change can't
  be told apart there either. On a floor of up to 5 bursts / s it is never
  learned as the gain. The real skies' floors measured so far sit far
  below that (see the shape gate's numbers above)
- **Raising the gain of a receiver that was losing over 3 dB to its own
  noise** can raise every satellite's C/N0 by more than the band's power,
  as a spoofer's stronger copies do: "more signal" (suspicious, weight 1),
  and the floor isn't learned anew - the step shows as interference until
  the floor creeps up to it (0.5 dB/min). At the roof Pi's 38.6 dB the
  tuner's own noise was ~1.2 x the antenna's (its switch to 44.5 dB: C/N0
  +1.4 dB, band +1.7 over one floor), so no step from there can; from a
  gain ~4 dB lower, raising it 4 dB would read C/N0 +2.6 dB with the band
  +1.4 dB
- **An antenna appearing is judged by its satellites** (*Jamming
  detection*): a cold search that finds fewer than 3 at 40 dB-Hz within 60 s
  of the step - an antenna whose sky is weaker, a GLONASS window with 2
  satellites, a search that finds the weak ones first (the real 200 s capture
  after 180 s without its antenna, before the searches started over: 5
  signals in 20 s, one at 40 dB-Hz) - shows the step as interference after
  the 60 s, as before. An antenna
  whose noise raises the band less than ~2 dB over the tuner's reads like
  signal (its satellites' power against so small a step): shown too. A
  jammer that arrives together with the antenna and leaves 3 satellites at
  40 dB-Hz is learned into the floor (J/N up to ~+3..+6 dB on the roof's
  one antenna; +10 dB on the 45 s five-antenna capture, why it passes
  there not measured: with its antennas and a +10 dB jammer both arriving
  at 15 s it printed "appeared: band power up 15.6 dB" and no jamming
  line, where the rule before called it jamming at 23 s - as it called
  every antenna that appeared); a jammer switched on over a receiver that
  tracks nothing is reported 60 s late (the Interference row shows the
  step and the wait meanwhile). Not done: a higher C/N0 bound where
  several antennas receive; a floor that later falls with every C/N0
  rising by as much, as the proof that interference was learned; the wait
  ended once a fix stands (one antenna, both arriving at 60 s: a fix of 4
  satellites under the jammer at 84 s, the jammer shown at 120 s). On
  several tuners the rule holds while no array is judged and nothing is
  tracked (the monitor reads the tracking tuner alone): a step on one
  antenna of a judged array - satellites tracked - is still judged by the
  array's coherent J/N, and a tuner whose power steps less than 3 dB over
  the tracking one's is not moved to (the round robin of the tuners
  reaches it)
- **A spoofer that turns its power up slowly** (over 10-20 s) on one
  antenna can be learned as a gain change before its copies' rise
  outgrows the band's since the power began to climb ("C/N0 up 2.0 dB"
  against the band's +3.1 dB, a ramp over 20 s): the floor is learned anew,
  as it was for every such step before the rise check; the copies' levels
  are still flagged when they rise together or stand equal
- **A takeover that starts inside a long told gap** on one antenna (+10
  dB copies, a 30 s gap): the gain check decides 2.5 s after the gap, while
  the satellites are still settling onto the copies - their C/N0 +4.2..+4.3
  dB against the band's +4.5 - and learns a gain change ("Band power up 4.5
  dB, C/N0 up 4.4 dB ... the receiver's gain changed"); 0.25-0.5 s later
  the rise is +4.6..+4.9 dB, but the floor is learned already and the gap
  cancels the sign. A lower bound (a fraction of the band's step) would
  catch it but not with a margin: the roof Pi's own switch from 38.6 to
  44.5 dB raised its C/N0 by 0.8 of the band's step (+1.4 against +1.7
  dB), the takeover at that moment 0.94-0.95. Gaps of 2-10 s, a
  calibration burst and no gap read the takeover as interference with the
  floor kept, and SPOOFING LIKELY.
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
  (their phases shrink with cos el): held back where this array's bearing
  would be wrong (*Near the zenith*); a satellite whose ephemeris / almanac
  isn't known yet (its first ~20-40 s) is judged by its signature only - in
  phase on every antenna: held; a larger array's satellites between its limit
  and ~70° get a bearing then (0.12 m: limit 40°) - and without the array
  fit (too few clean satellites - a spoofer of a few satellites spoils it)
  the rule is 70° - over a 0.08 m UCA's 66°, and a spoofer's copy of a high
  satellite then loses its bearing too
- Weak satellites need time: ~30 dB-Hz is found by the deep search (8 x 10 ms)
  in one pass over the PRNs (~30 s at the normal budget), then 30 s of
  subframes for the ephemeris
- GPS + SBAS alone (every other system off) keep the GPS receiver's code
  paths except the C/A pull-in refine + false-lock watchdog (on there too
  since 2026-10-23: *False locks*) - and none of the checks across systems
  and signals: GPS alone has no other system to compare with, and a GPS-only
  weak sky gets no station-position timing (the GPS regression stays the GPS
  receiver's)
- Several systems on one band share the search budget: GPS keeps its whole
  budget, the others share theirs - their first fixes come later beside GPS;
  turn the systems off that can't be in view. Regional satellites are gated
  once the station's location or a fix is known: QZSS (QZS-3 / PRN 199 at
  125-129 E, the others 85-165 E within 45 deg of the equator), BeiDou's
  GEOs (PRN 1-5 / 59-63, 55-165 E) and NavIC (25-140 E, 32 deg) are not
  searched where no such orbit gets above -5 deg (real ION 2017, 52 N 4.5 E,
  gave the strongest GPS satellite's slot to "J07", a cross-correlation); a
  wrong station location gates by it too (the boxes are generous)
- Slots: with more satellites than slots a system short of its share (the
  slots / the systems in view) takes one from a system over its share - a
  satellite without an ephemeris first, else its lowest - but never one 6 dB
  stronger than the newcomer, and the satellite that gave way is searched
  again first for 4 s. The fix then holds fewer satellites until the
  newcomers have their ephemerides (real ION 60 s: 9 at the end, 11 at the
  first fix: three GPS satellites gave way to Galileo ones whose ephemerides
  didn't come in the recording). At `cpu` Normal a rich L1 sky (6 GPS + 4
  Galileo + 2 QZSS = the 12) gives B1C no slot at all (a system keeps 6 of
  its satellites, and 4 with ephemerides aren't taken for one without), at
  Low Galileo none: such a system isn't in the fix, and its spoofer is seen
  only by the audit's signatures (*Spoofing checks*) - later than with slots
  (the B1C spoofer: one direction at 61 s at Normal, 29 s at High; a spoofer
  of PRNs the audit hasn't found yet waits for its next blind sweep at 1x -
  B1C ~6 min at Normal), and only with an array: one antenna doesn't see it
- A satellite genuinely in a spoofer's direction looks like its PRNs (the
  same signature) and is left out with them (the GPS-only spoofer scene's
  J07 / I10 at the spoofer's azimuth)
- A system left out for its second signals leaves the others' fix - with
  few of them, poor geometry (6 satellites over 3 clocks: HDOP ~10)
- Across systems (`xsys.cpp`): BeiDou B1I, GLONASS and NavIC L5 are alone in
  their bands - their broadcast offsets to GPS (A0GPS, tau_GPS, MT26) have
  nothing to be compared with (B1I's A0GPS and NavIC's MT26 are checked for
  their size only); the steps of a system's time need ~13 fixes of it first
  (a takeover in the first ~15 s after its first fix goes unseen by them);
  B-CNAV1's BGTO page comes every few minutes (the 75 s scenes saw none);
  a system that is the only one with an own fix can't be judged without the
  station's location (two disagreeing systems: weight 2, unattributed); the
  station's height is the median of the good fixes' (before one: free within
  -500..9000 m - a 2-satellite system's ranges at the station are then only
  judged by what no such height explains, so a spoofer whose error a height
  can absorb isn't seen there); a wrong station location makes every system /
  satellite "far" (then none is singled out by the position check; the
  station-position timing names the satellites); the QZSS L1S code phase is
  not compared with its C/A's (Doppler and direction only); a GPS satellite
  counts as sending L1C only once its L1C was tracked (the LNAV page-25 SV
  configuration isn't read); a first fix made before a second system has
  four ephemerides can still be the faked system's own (the Galileo-spoofer
  scene: Galileo alone at 30 s, 3 km off - the position check said so)
- The one-direction test with a 3-antenna 5.5 cm array (the false-alarm
  scenes' 3 antennas) groups 4 satellites of unknown directions in the
  first ~5-30 s of a clean sky now and then ("SPOOFING LIKELY" until the
  ephemerides place them, then "no signs" - the same at da432b4): the
  5-antenna 8 cm array of the other scenes doesn't
- The 10-bit weeks (LNAV, NavIC L5) take their era from a system whose week
  is unambiguous (Galileo's GST, BeiDou's, GLONASS's date) or the PC clock
  while it is trusted (`pc_clock`); with neither (GPS alone, a recording) a
  date before 2019-04-07 comes out 1024 weeks late. Against the PC clock the
  week is the latest not more than 256 weeks (~4.9 years) after the PC's, and
  a PC clock before 2026-11-01 (GPS week 2443, `WEEK_MIN`) counts as that week:
  a PC clock behind (a Pi without RTC / NTP - fake-hwclock) dates live data
  right, a recording up to ~14.7 years old keeps its date (`eph.hpp`
  `week_near`; it took the latest week not after the PC's, so a clock days
  behind the week's turn dated LNAV 1024 weeks early). The leap seconds: GPS's
  own UTC page at once, another system's (Galileo word 6 only from a healthy
  satellite, BeiDou, QZSS, NavIC, SBAS MT12) once a second satellite sends the
  same; until then the UTC time says "leap seconds assumed" (18)
- Samples lost without a word and without a satellite lost read as a forward
  step of every signal's time alike; so does a spoofer stepping every signal
  ahead at once by less than 1 s. Without a trusted clock the two can't be
  told apart: such a step counts as lost samples (the "Input" row) and the
  fixes wait for the channels to decode their time again. With `pc_clock` on,
  GPS time ahead of this PC by more than 2 s is flagged - the bound on walking
  the time ahead that way; with it off there is none. The same holds for a
  takeover that comes with an outage (the receiver infers a gap) and steps the
  time ahead once, alike on every satellite. Steps back, steps that differ
  between satellites or systems and the systems' offsets moving stay findings
- A replay delayed by less than the decoder's own lateness is not seen by the
  PC clock check while the machine is starved (the lateness counts as the
  pipeline's); a replay's delay stays when the machine keeps up again, and the
  check sees it then
- The PC clock check compares only a fix whose time moves on with the
  samples since the last one. A fix that stands still (held, or coasted
  through an outage) says nothing about GPS time. So a takeover is caught
  through the PC clock only once the receiver has fixed on the spoofer and
  the spoofer's time is off by more than 2 s
- Galileo I/NAV takes a step of its time under 0.5 s without a word (the
  page's time word fits the running time to the second). An attacker gains
  nothing the other checks don't see: a step of one system's time moves its
  offset against the others' (the systems' offsets check), and a step of
  every system alike is the lost-samples case above
- GLONASS: after a cut of whole 2 s (the strings' own period) the time mark
  comes back where it was, so the string's time is taken from its running
  count until string 1 (every 30 s) says the time of day again. A spoofer
  stepping GLONASS by whole 2 s could hold a wrong time that long. GLONASS
  is alone in its band, so only the PC clock check (over 2 s) sees that
- GPS almanac pages are not read (GPS searches stay blind; the other systems'
  searches use an almanac once a decoder provides one); not yet tried on the
  live array (it needs GNSS antennas) - expect the R820T's noise figure at
  L-band to cost a few dB of C/N0 against a dedicated receiver

### GLONASS

- One tuning holds 4 of the 15 channels (~2 satellites in view from NZ on
  average): GLONASS alone rarely has a fix - its bearings, checks and time
  don't need one. No automatic window choice (the almanac would have to
  survive the retune's reset)
- Weak signals: acquisition to ~28 dB-Hz; below ~32 dB-Hz the pull-in (1 ms
  FLL) can end 50-100 Hz off and the 10 ms FLL can't tell (its +-50 Hz
  ambiguity): the satellite is acquired but not locked - from 29 dB-Hz on one
  generator's scenes, 32-33 on another's. GPS's 20 ms bits allow the 5 / 10 ms
  FLL from the start; GLONASS's 10 ms meander needs those sums aligned first
- A GLONASS fix on real signals not had: the real recording holds 2
  satellites in a window (its strings, ephemerides, time and almanac are
  right; the 4-satellite composite of it has a degenerate geometry); the
  4-satellite fixes are generated / simulated (two independent generators,
  bladeGPS from real broadcast ephemerides)
- Inter-frequency biases of the R820T / RTL2832U across the window (each
  GLONASS satellite sits elsewhere in the 2.4 MHz) are not calibrated: they
  enter the fix as per-satellite range errors (unmeasured)
- A strong swept jammer (+20 dB) leaves the satellites tracked but fails
  their strings: 1 of 4 ephemerides in 30 s
- A satellite blocked for longer than the 4 s re-acquisition window waits
  for the passes (5 s retry for GLONASS); its time comes back with its first
  string (from the others), its ephemeris is kept

### BeiDou B1I

- Blind D1 acquisition ~33-35 dB-Hz (1 ms coherent): weaker D1 satellites
  are found only by the aided 10 ms search, after the first fix and their
  almanac (D2 SF5 pages: 6 min per cycle; D1 SF4 / 5: 12 min; the expanded
  SV 31-63 groups take a superframe each)
- A D2 ephemeris needs all ten subframe-1 pages of one issue (30 s); a GEO
  under ~34 dB-Hz loses pages to bit errors - no soft combining of the
  repeats yet
- Cross-correlation of very strong satellites (50+ dB-Hz) can start a
  channel on another PRN; it is dropped as a cross-correlation within 0.5 s
  (and retried after 20 s). Next to 52-55 dB-Hz GEOs the blind search missed
  32-36 dB-Hz D1 satellites for 60 s (no almanac yet for the aided search)
- With every slot used, a satellite found less than 3 dB stronger than the
  weakest ephemeris-less one waits: at 12 slots the 12 strongest are kept
- Not verified: a full D1 fix by the plugin from a real recording (the 30 s
  file ends before a D1 ephemeris - the verifier's own solver confirmed the
  decoder's D1 transmit times), a KrakenSDR at 1561 MHz (the RTL's band
  edge vs the +-1.04 MHz replica)

### BeiDou B1C

- The blind search is costly: a 10 ms code at 50 Hz bins over 63 PRNs - with
  the whole budget (`cpu` High, GPS off) ~0.2 s per PRN, beside GPS ~0.5 s;
  B1C satellites come ~10-40 s after GPS's. The almanac (subframe 3 pages 2 /
  4) aims the search for the rest once a frame is decoded. The GEO PRNs (C01-C05,
  C59-C63 - the ICD: no B1C) are searched too (~16 % of a pass)
- Blind acquisition down to ~31 dB-Hz (in band), aimed by an orbit 30 dB-Hz
  (29 / 27 dB-Hz not found in 360 s); the message itself decodes down to ~24
  dB-Hz
- GPS keeps its whole acquisition budget beside B1C; B1C and the other lists
  get their shares of it on top (a system none of whose satellites two whole passes found
  keeps a quarter of its share - B1C's passes take minutes, so that helps only
  in the long run). Turn `bds` off where no BeiDou is in view
- CPU: at `cpu` Normal B1C has up to 6 of the 12 channels; a Raspberry Pi 5 is
  ~3-4x slower per core - turn `bds` off there if the plugin's share of a core
  matters
- SISA / SISMAI are shown as raw indices (their definitions are still
  unpublished, ICD 7.16 / 7.17)

### QZSS + L1C

- L1C/B acquisition late (*QZSS*); a C/A-family satellite whose Doppler is a
  whole kHz from a 10 dB stronger one is refused as its cross-correlation
  (GPS's rule - QZSS's small Dopplers make it rarer, not impossible)
- Region gating only once the station's location or a fix is known (*GPS /
  every system*): before that QZSS is searched everywhere (`qzss=0` saves it)
- The SV configuration page (page 55 starting "))") is recognised, not
  decoded
- The QZSS ionosphere (SV 56) is read, the fix uses GPS's page 18
- QZNMA (SV 60 / L1C subframe 3) is counted, not authenticated
- CNAV-2's clock / ephemeris are a cross-check only (not used in the fix)

### SBAS + QZSS L1S

- UNVERIFIED (no DO-229 copy, no real example): the MT12 tail after the GPS
  UTC part (UTC id, TOW, WN, GLONASS) - shown, not used; MT10 / 27 / 28 not
  decoded; MT1 mask positions 139-210 (only GPS 1-37 is corrected); MT17's
  3 / 3 / 4 velocity split. The research's "MT17 t0 at bit 211" is a typo:
  bit 215 (3 x 67 + 14; its verifier read it there)
- No GEO ranging (SBAS satellites stay out of the fix): would need a
  per-satellite in_pvt (URA < 15 and MT17 ranging on)
- Corrections without the degradation / integrity model (MT7 / MT10 / UDRE /
  GIVE only gate - no weighting by them), no range-rate corrections
- Acquisition: GEOs are found down to ~36 dB-Hz (the row's 20 x 1 ms deep
  search, shared with GPS's search budget - deeper would cost GPS); two
  signals of one GEO PRN about as strong (a counterfeit beside the genuine
  one) leave its search's two peaks within 15 % - not acquired, and not
  flagged (the second-signal check runs on ranging satellites)
- The direction check needs >= 6 ranging satellites with clean signatures
  and a planar array (the KrakenSDR UCA / ULA); a GEO above ~75 deg can't be
  told apart from the zenith by this small array
- A 1 ms slip is found only once 5 expected messages failed: its time_at is
  1 ms off meanwhile (SBAS doesn't range)
- The time after a looping recording's seam comes back with the GPS
  satellites' next subframe pair (~30 s); the seam is not flagged from the
  SBAS side
- L1S: decoded but not applied; tested on synthetic streams only (the real
  recordings too short)

### NavIC

- DME pulses aren't blanked: in the tests (peaks up to +21 dB) the satellites
  keep their lock, a station nearer than that (an airport's) wasn't tested.
  Two channels on one frequency (X / Y) are one talker
- NavIC L1 hasn't been checked on air (frame / overlay alignment, BCH loading,
  interleaver orientation - both tried; TOI 400's meaning); only NVS-01 (PRN
  10, its slot in codes_irn_reg.cpp) is searched - a new NVS satellite needs
  its slot there; without GPS (no own fix) it is never searched. The playback
  entry is made for Auckland (its slot has to be up at the receiver's fix)
- The ionosphere outside India (MT11's polynomial extrapolated), the MT18
  text's character set (ASCII assumed): unverified
- The NavIC - GPS bias read with a band-limited BOC replica: +11.6 ns on the
  verifier's unfiltered L1 test chips, -2 ns on the generator's
- A heavily quantised input (the real recording: kurtosis 1.46) isn't seen as
  clipped by the monitor; its spoofing false alarms are gone by the two-search
  rule, the other checks weren't tried on such input

### Galileo

- The E1 transmit time is right on four real recordings (*Tests*: residuals
  within +-0.4..7 m at the known position, Galileo-only fixes 3-20 m off):
  bladeGPS's `galileo-e1` pseudoranges, 0.1-0.6 ms off each other, are that
  simulator's. The RTL-SDR's (ION 2017) Galileo - GPS read -34 ns against the
  broadcast +9 ns, a wideband front end's 1-3 ns: the RTL's group delay for
  BOC against BPSK - it enters the fix as Galileo's clock, and the GGTO check
  (300 ns) tolerates it
- OSNMA on genuine broadcasts: no tag failed in ~430,000 (Galmon December
  2023 + July 2025, *Tests*) - the December 2023 log's 11 "failures" were its
  own: page 15 filed as page 8 (word type 16, sent in both, names no time). The ICD notes one way a
  genuine tag can fail: the DVS bits differing between E1 and E5b in a
  sub-frame (an E1-only receiver may then fail that ADKD 0 tag) - not seen
  in these 10 days; it would be a weight-3 finding for 45 s
- OSNMA itself can't tell a spoofer that never sends OSNMA from a sky without
  it: an "OSNMA absent" finding needs OSNMA received before (within 30 min),
  or a chain in force. A spoofer that strips OSNMA from the start is left to
  the other checks (direction, second signals, position, time). One that
  breaks the CRC of the page it would withhold (instead of zeroing its
  field) looks like page loss to a weak signal - no keys, no "absent" sign
  (its own satellites then lose that page's navigation word too, and every
  satellite stays unauthenticated); left to the other checks as well
- A signal replayed with a delay under 165 s is still authenticated - from 15
  s on by the slow MAC (ADKD 12) only, the Receiver Guidelines' rule; the PC
  clock check (`pc_clock`) flags its time. With `osnma_cold_start` the coarse
  time comes from the signal itself, so OSNMA can't catch a replay at all
- The debug playback loops: OSNMA authenticates in the first pass only (after
  the seam the signal's time is 200 s back)
- A public key verified once is lost when the plugin process restarts (the
  engine lives in `kept_state`, which survives a reset or retune but not a
  restart). The receiver then waits for the next DSM-PKR window again, up to
  5.5 h. The SDK has no place for a plugin to keep state. A possible host
  feature, not built: the plugin stores the verified DSM-PKR's content (NPKT,
  NPKID, the key, MID, the 4 Merkle nodes) and each root's PKID floor through
  an SDK call pair (e.g. `host.state_put(name, bytes)` / `state_get`, kraken_doa
  writing a small cwd-relative file per plugin). At start the plugin feeds it
  to `Engine::add_public_key()`, which checks the Merkle proof against the
  compiled-in root again and refuses a PKID below the floor ([RG] 3.2 allows
  "a previously stored Public Key"; [RG] 4.2.2). A changed file then can't
  add a key, so the trust model stays the same
- Blind Galileo searches beside every other system share the search budget:
  in a cold start with every system on, satellites under ~36 dB-Hz wait for
  the deep pass - turn off the systems not in view
- Satellites above ~70 deg elevation have no usable bearing on the horizontal
  array (E01 at 75 deg, E12 at 80 deg off in the tests) - held back there now
  (*Near the zenith*), as for every system;
  with only two antennas the spatial test can call genuine satellites "one
  direction" (the playback entry uses three)
- "OSNMA authenticated" events of a sub-frame can come up to a second before
  the line saying the DSM-KROOT that made them possible was verified (the
  engine's events are reported once a second)
- Not done: NeQuick-G (the GPS Klobuchar ionosphere is used), E5 / E6

## Sources

- GPS: IS-GPS-200 (public: signal, codes, LNAV, orbit / clock algorithms,
  Klobuchar); IS-GPS-800J (L1C, CNAV-2, LDPC); RTCA DO-229 SBAS G2 delays (as
  published in open-source receivers' tables). gps-sdr-sim (Takuji Ebinuma,
  MIT) only as an independent test signal source, not in the repository.
- GLONASS: ICD L1 / L2 FDMA, Edition 5.1 (2008, public: code, strings, the
  PZ-90 equations - two misprints corrected as the research found, the
  almanac algorithm and its example); RINEX 4.00 for the reference
  ephemerides. bladeGPS (djayuffe fork, MIT) only as an independent test
  signal source, not in the repository.
- BeiDou B1I: BDS-SIS-ICD-B1I-3.0 (CSNO, 2019); RINEX broadcast files
  BRDM00DLR / BRD400DLR (DLR via IGS); test recording: Pocket SDR's
  B1IB2I_20220114_005132_12MHz (T. Takasu, BSD-2); simulators Siren / NSL-SDR
  (BSD-2) and bladeGPS (MIT) - used as test signal sources only.
- BeiDou B1C: BDS-SIS-ICD-B1C-1.0 (CSNO, Dec 2017,
  http://en.beidou.gov.cn/SYSTEMS/ICD/): signal, codes (Tables 5-2..5-4),
  B-CNAV1 (6.2, 7), BDGIM (7.8.2, Tables 7-11 / 7-12), user algorithms. The
  research's transcriptions were cross-checked against Pocket SDR (T. Takasu,
  BSD-2; tables compared as numbers, no code taken). The real recording:
  Pocket SDR's sample `E1E5B_20220114_005501_24MHz.zip` (BSD-2 repository),
  its broadcast check against IGS BRDM00DLR_S_20220140000_01D_MN.
- QZSS: IS-QZSS-PNT-006 (L1C/A, L1C/B, L1C, LNAV / CNAV-2 differences),
  IS-QZSS-L1S-009, IS-GPS-800J (L1C, CNAV-2, LDPC), IS-GPS-200 (LNAV); QZSS
  orbits / Dopplers checked against IGS / DLR broadcast RINEX 3 (BRDM00DLR
  2021-2026).
- SBAS: ICAO Annex 10 Vol I App. B (preamble, timing, message types,
  time-outs); IS-QZSS-L1S-009 (framing, FEC figure, CRC, SLAS types 47-51);
  RTCA DO-229's layouts, IGP bands, UDREI / GIVEI tables and user algorithms
  as RTKLIB 2.4.3 sbas.c implements them (BSD-2-Clause, (c) 2007-2020 T.
  Takasu); the research's verification incl. the real MSAS messages of
  RTKLIB's test log (BSD-2) and GPS.gov's L1 C/A PRN assignments (Jan 2026)
  for the PRN allocations; the GEOs' inclinations (satcat, 2026-10-21) for the
  Doppler tolerance.
- NavIC: ISRO-IRNSS-ICD-SPS-1.1 (L5 SPS), ISRO-NAVIC-ICD-SPS-L1-1.0 (L1 SPS);
  the real L5 recording Zenodo 10.5281/zenodo.5699785 (A. Dey, CC-BY-4.0) as
  test data only.
- Galileo: the Galileo OS SIS ICD (2.1; the E1-B / E1-C codes and CS25 of
  its annex, (c) European Union, stored under its Annex H authorisation), the
  OSNMA SIS ICD 1.1 and the OSNMA Receiver Guidelines 1.3. The GSC's (European
  GNSS Service Centre) OSNMA test vectors were used from a local download only (not in the
  repository - GSC terms). The operational Merkle root is the GSC's, as
  redistributed in OSNMAlib's data files (EUPL-1.2: data only, no code read
  or copied) and checked against its live-sky recordings' DSM-KROOTs.
  bladeGPS (MIT) only as a test signal source, not in the repository.
