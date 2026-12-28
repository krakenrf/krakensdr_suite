# GNSS plugin

Moved verbatim from `kraken_doa_v2/CLAUDE.md` on 2026-12-03, when the gnss
branch was brought up to date with main (main had moved every topic to this
folder on 2026-10-24); only the DF list's emoji became main's icon names. Not loaded automatically. *Italic* topic names refer
to the other files in this folder (index: `README.md` here, or the table in
`kraken_doa_v2/CLAUDE.md`).

**GNSS (`plugins/gnss/`, was `plugins/gps/`; README.md there - every system, check and test):**
- The user's request (2026-10-21): a GPS decoder that also detects terrestrial
  jammers and spoofed signals; extended 2026-10-22/23 to every constellation
  the 2.4 MHz can hold, renamed `gps` -> `gnss` (v2.0; `dig_report.cpp
  renamed_plugin`: a saved `PLUGIN:gps` VFO loads as gnss). `fixed_freq_hz`
  1575.42 MHz (picking it tunes L1), `sample_rate` 2.4 MHz, `min_vfo_rate` 2
  MHz, manual only, talkers, map, multichannel (every antenna in coherent mode
  with DoA on; one otherwise - the receiver and the one-antenna checks work
  the same), `tunes` (the `band` option asks `Host::tune` once)
- ONE band per tuning (`band`: auto = the band the VFO is on, else L1): L1
  1575.42 MHz - GPS C/A + L1C, Galileo E1-B / E1-C, SBAS, QZSS L1C/A / L1C/B /
  L1S / L1C, BeiDou B1C, NavIC L1 (NVS-01); B1I 1561.098 MHz - BeiDou D1 / D2;
  G1 - GLONASS L1OF, 4 FDMA channels per `glo_window` (auto 1601.719 MHz =
  k -2..+1; windows 1-4 cover k -7..+7); L5 1176.45 MHz - NavIC L5 SPS.
  Options: systems `gps sbas gal bds qzss l1c glo irn` (all on), `sbas_corr`
  0 / 1 / 2 (MT0 too), `osnma` / `osnma_root` / `osnma_cold_start`,
  `anti_jam`, `pc_clock` (off for recordings), `sats_map`, `pos_tol` (300 m),
  `cpu` 0 / 1 / 2 = 8 / 12 / 16 slots and 700 / 1500 / 5000 FFTs per second
  of search (x6 for a cold start)
- The panel's layout (2026-12-18, Carl: the controls were "scattered amongst
  the decoder window"; the generic `kp::Option` group / advanced / when and
  `Host::option_state`, *decoder-plugins.md*): the row is `band`, `glo_window`
  ("Channels", `when = "band=G1"`: drawn exactly while the user's Band is
  G1; band auto no longer applies a chosen window - it stays on the VFO's) and the group "Systems" - chips GPS,
  Galileo, BeiDou, QZSS, SBAS, NavIC, GLONASS (`gps gal bds qzss sbas irn
  glo`); everything else is advanced, in the Settings panel: Signals (`l1c`,
  `sbas_corr`), Galileo OSNMA (`osnma`, `osnma_root` "More Merkle roots
  (hex)", `osnma_cold_start` "Without a PC clock"), Protection (`anti_jam`,
  `pc_clock`, `pos_tol`), Display (`sats_map`, `zenith`), Performance
  (`cpu`). Keys, values and help texts unchanged (saved settings load as
  before); `band`'s choice labels shortened to "L1 · 1575.42 MHz", "B1I ·
  1561.098 MHz (BeiDou)" ... and `glo_window`'s to "k -7..-4" ..., the
  systems of L1 and the windows' centre frequencies moved into the help
  texts (the page's row was 450 px for Band alone). The declaration order
  changed (the row first, then the groups): the options reach `option()`
  at start in that order - the three L1 runs of the orchestrator's check
  (D1 5 antennas, D1 CH0, the 200 s capture, `--verbose`) gave
  byte-identical output before and after, the state lines and the
  wall-clock "decode time" line left out; CPU the same (user 9.5-10.2 s
  both, interleaved), self-test 0 failed.
  Run-time states (`option_states()` in decoder.cpp, called from
  `outputs()` right after the Satellites fact, once per second of input; the
  SDK passes on only a change): per system chip, `inactive` + a note "on the
  G1 band" / "on the L1 and B1I bands" (the `bands()` whose centre carries a
  supported signal of it: `sigs_in_band` + `code_available`) while the RF
  received (`rx_.rf_hz()`) carries none; else the badge = the Satellites
  row's own `nsys` count while the system is on and > 0. Nothing is sent
  before the RF is known, nor while the RF carries no supported signal and
  the plugin's own retune is pending (`tune_to_` set: picked at 1090 MHz with
  Band = Auto - the first pass's "all inactive" flashed before the L1
  states); an RF that stays foreign (the once-per-setting retune spent -
  the user moved the VFO off every band after it - refused 3 times, or an
  offline run) is reported: every chip inactive. kraken_doa keeps the states
  across a RESET (2026-12-18, the coordinator's click journey: the page
  blanked and refilled the strip at every retune); no run-time `hidden` (a
  control must not appear and disappear by itself)
- Structure - a system is new files only: `signals.cpp` the signal table +
  registries (`CodeReg`, `SigTuneReg`, `NavReg`, `LnavPageReg`, `MeasCorrReg`;
  two of one signal fail the self-test), `codes_<sys>.cpp`, the message
  decoders `nav_lnav` / `nav_qzss` / `nav_cnav2` / `nav_inav` (+ `osnma`,
  `crypto`) / `nav_d1d2` / `nav_bcnav1` (+ `ldpc`, `bdgim`) / `nav_glo` /
  `nav_sbas` (+ `sbas_corr`) / `nav_irn` / `nav_irn_l1`, `eph.cpp` every orbit
  model (Kepler with the CNAV terms, BeiDou GEO, GLONASS RK4 PZ-90.11, SBAS ECEF
  states; `Eph::msg`: two messages of one satellite - B1I / B1C, NavIC L5 /
  L1 - the tracked signal's wins, `eph_claim` / `eph_last` / `eph_store`),
  `receiver.cpp` + `acq.cpp`, `pvt.cpp` (a clock per clock group; GPS + QZSS
  share one; `pvt_gps.cpp` the GPS-only solver), `monitor.cpp`, `spoof.cpp`,
  `xsys.cpp` (checks across systems / signals), `decoder.cpp`
- Receiver: every ms FFT'd once (500 Hz coarse bins x whole-kHz shifts, Kc ms
  coherent by a small DFT across the ms, K blocks non-coherent, Gamma(K)
  threshold 1e-4 per search); passes 8 x 1 / 8 x 4 / 8 x 10 ms (~29 dB-Hz),
  +-10 kHz (+-5 once the oscillator is known from an ephemeris + the station),
  a lost satellite searched first near its Doppler for 4 s, now and then each
  tracked PRN with its code phase masked (the second-signal check). GPS +
  SBAS keep the original GPS receiver's scheduler and its whole budget; every
  other signal has a list of its own sharing the budget on top, aided by an
  almanac / ephemeris / the same satellite on another signal; QZSS, BeiDou's
  GEOs and NavIC are not searched where their orbits stay under -5 deg (once
  the station's location or a fix is known). Slots: `cpu`'s 8 / 12 / 16 + up
  to 3 SBAS GEOs + ONE for a second signal (L1C / L1S, in turns: 60 s on, 5
  min off), shared over the systems in view (a system short of its share
  takes a slot of one over it - without an ephemeris first, never one 6 dB
  stronger than the newcomer; the one that gave way is searched again first;
  a satellite whose clock group has < 2 takes no free slot for 20 s after a
  ranging one of a group with 2+ was lost - loop seams, `newcomer_waits`).
  A GEO only ever holds one of its GEO_SLOTS (2026-12-16: `slot_for` let a
  4th-7th GEO take a free regular slot, and `victim_of`'s keep_geo spared every
  GEO while any of the 20 physical slots was idle - always at `cpu` 0 / 1 - so
  the roof's 7 GEOs held 4 of the 12 while G04 at 47 dB-Hz, three Galileo and
  six B1C satellites waited); a GEO past them replaces a silent / 6 dB weaker
  one, never the one `sbas_corr` uses (`corr_geo()`, sbas::State::corr_geo).
  A ranging satellite that gives the fix nothing (`useless()`: its ephemeris
  says unhealthy - E14 at 52 dB-Hz -, or no data time after `DEAD_MS` 60 s
  tracked) gives way first to a ranging newcomer; an unhealthy newcomer takes
  only a free slot. A satellite's worth is its ranging worth plus its DATA
  worth (2026-12-16, the gate's regression: the roof's E14 - unhealthy, the
  eccentric pair with E18, 45 dB-Hz, the sky's strongest OSNMA sender - was
  dropped as useless 0.23 s after its ephemeris, and the DSM-KROOT never
  completed in 1230 s): `data_keep()` - `osnma_need` (nav_inav's
  `osnma_needs_data`: 0 off, 1 chain in force, 2 every sender helps) and
  `osnma_sender` (`sends_osnma`: 1 / 0 / -1, unknown kept while tracked <
  OSNMA_UNKNOWN_MS 30 s) - makes an unhealthy Galileo sender no longer
  `useless()`, never a share-rule victim, and a `data_ch()`: it holds one
  of `data_slots()` (1 / 2) beside max_ch, not a fix satellite's slot (kept
  in a regular one it cost the 400 s scene's fix a satellite: 11.4 -> 10.4);
  past them trim drops the weakest; an unhealthy sender found takes a data
  slot, else only one that gives the fix nothing; a healthy sender takes a
  free data slot when no regular one is free while every sender helps (the
  share rule had left E27 unsearched); a data channel (`Channel::data_slot`
  or unhealthy) is never `useless()` nor anyone's victim; the governor ranks
  one after every other not-in-fix channel and doesn't count it in its
  slots. The 400 s scene (the 20-minute capture's first 400 s, one channel,
  pc_clock=0 osnma_cold_start=1 sbas_corr=1, governor off, with the gate's
  OSNMA trace): E14 tracked from 21 s to the end (75c0c63f: dropped at 82 s
  for G04), E27 found at 87 s (never), 3 senders, the DSM-KROOT complete at
  174 s (never in 400 s; bf819041 ~245 s), fix 100-400 s 12.4 satellites,
  HDOP median 1.06 (11.3, 1.11). Self-test invariant S6 (a sky with unhealthy
  strong Galileo senders at osnma_need 0 / 1 / 2): such a satellite never
  gives its slot to a newcomer, and one found gets a slot while one gives
  the fix nothing; the old useless() fails it (trial 18: J01 took E01's).
  What else "useless" throws away, judged: an SBAS GEO with corrections in
  use is never one (GEO_SLOTS, `corr_geo` kept), a QZSS L1S is a second
  signal in its own slot; an unhealthy GPS / BeiDou satellite's almanac /
  UTC / ionosphere pages are sent by every healthy one too - dropped. What
  the share rule guarantees a system (`victim_of`): it
  takes a satellite without an ephemeris only from a system tracking more
  than max(share, KEEP_MIN 4), and one with an ephemeris (its lowest, maybe
  in the fix) only from a system tracking more than max(share, KEEP_SYS 6),
  and only when no system over its share has one without an ephemeris to
  give - so the system that gives keeps >= 4 (>= 6 when the fix loses one),
  never the 1 that adds nothing or the 2 that add one equation. The other
  ways out are not counted against a system: second signals, `useless()`
  ones (no fix part), its own weaker one without an ephemeris (REPLACE_DB),
  and the governor - which sheds by HDOP worth per CPU second, so a system's
  lone satellite (worth ~0: it pays only its own clock) goes first, by
  design. The roof's 200 s capture (2026-12-16) shows it working at `cpu` 1:
  G02 (in the fix, GPS 7 -> 6) gave way to a third BeiDou (its 2 -> 3: 1 -> 2
  equations), mean HDOP 1.41 -> 1.16, fix 6.7 -> 9.1. And at `cpu` 2 its
  cost: E30 (74 % of the time in the fix before) is no longer found - not
  the Doppler bound (its two searches passed it: 12 s, clock unknown, and
  44 s), not the budget: both were pass-0 integrations that missed it at
  ~34 dB-Hz, and from 40 s on Galileo held its share (4 of 16 over 4
  systems: E07 / E08 / E32 + E14's row, then E27 in E14's place - E14
  unhealthy) with GPS at 7, so E30 had no slot it could get and was not
  searched (`room_for`; 152 of its 154 turns). Before, a GEO (S122) gave it
  its slot - a rule taken out (GEOs hold their own GEO_SLOTS). First come
  first served beyond the shares is the rule; a worth-ranked victim (a 7th
  GPS for E30) was tried (e5896378's draft) and churned: G09 dropped and
  took G27's slot 30 ms later. Proof: the self-test "slot rules" (1200 randomized skies
  from the roof / poor / GPS-only / outage / jammer envelopes, invariants
  S1-S5; the mutants it catches are listed in the README's *Tests*).
  Probation (2026-12-16, `Channel::proven` / `prob`, `Receiver::proof`,
  `settle`, PROB_SLOTS 2 beside the others in MAX_CH): a find is unproven
  until `proof()` - TRACK, not reconverging, past its first PROVE_XC_MS 3 s
  of the young cross-correlation tests (xc_from_ms), then its data's time, or
  PROVE_LOCK_MS 1 s of lock unless it sits on the whole-kHz line of a proven
  `line_pair` channel XC_PROVE_DB 15 dB stronger (a cross-correlation locks
  and carries the strong one's bits); a GEO / L1S needs a message.
  `slot_for` still gives a free slot or one that gives the fix nothing
  (`victim_of`'s first categories, a silent GEO) at once; a victim the share
  rule / REPLACE_DB / `geo_victim` would pick is `need_proof`: the find goes to
  a probation slot (`prob_free`), never into the victim's slot. `room_for`
  answers the same (a need_proof victim counts only with a probation slot
  free). Once proven, `settle()` gives it a free slot or the victim the rules
  pick with its TRACKED C/N0 - from proven channels only (proven_only: an
  unproven victim is waited for, it proves itself or goes); not proven in
  PROB_MAX_MS 8 s a probation slot's channel is released (retry 20 s,
  `prob_expired`). One in a regular slot is never released for that: it is
  `stale()` and victim_of's first ranging victim for any find (with
  `useless()`; not a GEO - geo_victim's silent rule - nor a data slot). The
  release of one in a free slot under 32 dB-Hz (33256406's
  UNPROVEN_KEEP_CN0) cost weak-GPS-osc+3ppm 1ant its G05 (29-31 dB-Hz, PLI
  0.3 for 8 s): first fix 70 s, not 52. G05 was a false lock 50 Hz off
  (PLI 0.26-0.62, over false_lock's 0.5 x pli_lock part of the time: moved
  only at 44 s, -45.7 Hz); false_lock's "no phase lock" now also holds while
  locked_ms < PROVE_LOCK_MS (`fl_nolock_on`, GNSS_FL_NOLOCK=0 off): moved at
  24.2 s (-54.7 Hz), first fix 52 s; weak-GPS def / 1ant 46 / 46 s, the 45 s
  roof table identical. Self-test S9 (mutants
  stale_released, no_stale_victim). An unproven channel's loss feeds
  neither reacq_ nor loss_ms_ (the inferred gap) nor lost_ (newcomer_waits):
  the roof's false G06, "lost" at 3.5 s, had kept the first Galileo finds out
  for 20 s. Probation channels count in no share, no slot count, no governor
  rank (trim releases them first). Measured: proof 3.2-3.5 s after the start
  on every real channel of the roof's captures (p99 3.5 s on the 200 s one,
  387 channels over 20 starts of the 45 s one: p99 4.4 s - one G27 at 36
  dB-Hz held 45 Hz off by a false lock until the watchdog, 15.9 / 20.4 s) and
  in the weak scenes (28-34 dB-Hz: 3.3-3.5 s); false finds never proved and
  read 16-28.6 dB-Hz tracked (the 20-minute capture's 9 and the 45 s one's
  44). `GNSS_PROBATION=0` turns it off (every channel proven at start).
  Re-take (2026-12-16, `Receiver::held_` / `hold` / `free_slots`,
  acquisition_multi step 0, `Job::held`): `hold()` takes a proven ranging
  primary signal - lost (the loss branch, instead of `reacq_`), released by
  the governor (`gov`: `t_ms` kept at now while `gov_trim`), a `make_room`
  victim (`rule`). It is searched as a REACQ job with `aid_of()` (else
  `fc` minus the clock change, span 400 + 4 Hz/s up to 1 kHz), K / Kc of pass 1
  under 36 dB-Hz, pass 0 above. Order: `rule` last, then the fix worth, then
  C/N0. A `rule` one needs more free slots than the fresh (under 3 tries,
  not due) lost / released ones. With no credit, acquisition_multi returns
  (the passes wait). The GPS-alone path (`acquisition()`) keeps `reacq_`.
  Gap trains (the 200 s capture, `--cpu-pace 1.5 --gaps`: 6 cuts of
  0.5-0.9 s within 8 s, from 60 s and from 120 s): the fix count is back 2 s
  after the first train either way. G16 (lost) is back in the fix at +15 s;
  before, it was gone for 80 s. After the second train the count is back at
  +9 s either way: C06 is out from +3 s to +9 s, but it fades out of the fix
  at the same time without gaps too (26-22 dB-Hz). Under 3 s for a lost
  satellite would need its time handed over from the lost channel (a
  sub-frame read again: 6-12 s); not done. "No solution (8 of 9 satellites
  have an ephemeris)" (the field, after gaps) now says what keeps them out
  of the fix: "3 of 8 satellites usable, 4 needed (5 locking again)" -
  locked under 0.5 s, coasting, or re-converging after a gap; their time not
  read yet; under 28 dB-Hz (`no_fix_why`, the admission of `measure()`).
  The SDK's offline host takes `--gaps` with `--realtime` / `--cpu-pace`
  (the cuts merged with the pipe's overflow). A 180 s starvation (6 busy
  loops beside the decoder): single runs, re-take on and off, differed more
  between runs than between builds - not proven either way.
  Later first finds traced to no slot rule (2026-12-16): the roof 5-tuner
  capture's G14 (0.6 s on f68d3719, 3.9 s since 4322aa45: the near-miss
  re-search of G11 shifts the later searches by one block; G14's pass-0
  metric on its new block 4.13 against 5.04, found by pass 1), GAL-only
  1ant's E24 (a near-miss 7.80 / 7.86, its re-search on later samples 6.37,
  found at 51 s; first fix 5 satellites / HDOP 2.7 instead of 6 / 1.2) and
  the OSNMA-forgery scene's E18 (35.4 s on f68d3719 too: pass 0 at 13.96 s
  0.78 x the threshold, second ratio 1.199 - just under the near-miss
  levels; NEAR_MT 0.75 / NEAR_SR 1.19 found it at 14.6 s with the first
  fix unchanged, but tripled the noise near-misses, 2 -> 6 of 549 - not
  changed). A marginal 1 ms x 8 detection depends on where its block starts:
  the re-search with twice the blocks brought GAL-only's 6 / 1.2 and G14's
  0.6 s back but moved weak-GPS's first fix 46 -> 70 s; with its credit kept
  for it as well, weak-GPS 40 s but osc+3ppm 52 -> 92 s - neither kept. L1-spoof-GPS with antennas 3-4 dead: 8 satellites in the first fix
  on f68d3719, 33256406 and this commit alike (the 7 not reproduced).
  Gaps (2026-12-16): `Decoder::gap(n)` -> `Receiver::gap`: `bad_` gets the
  cut [end_, end_ + n), end_ and acq_credit_end_ move by n (no search credit
  for it), t0_host back by n / FS (time_of(end_) = Host::time()); epoch()
  jumps the whole epochs inside a told cut at once (nav->gap per epoch, phase /
  cyc by fc) and checks "fell out of the ring" only for an epoch it correlates
  (one across the cut's edge is older than the ring). `gap_within(s, &g)` -
  told or inferred (>= 3 ranging satellites lost in 2 s: `loss_ms_`) - is the
  one question for the rest. A told gap carries only n: the plugin can't
  tell its own pipe's overflow (the strongest evidence of a CPU shortfall)
  from a drop upstream (heimdall's, kraken_doa's). An SDK note for later:
  `gap(n, kind)` with kind PIPE_OVERFLOW / UPSTREAM - the plugin host
  counts its pipe's overflows already. The CPU governor (decoder.cpp `govern`): the
  wall time run() takes per input second (max with the thread's CPU,
  CLOCK_THREAD_CPUTIME_ID; GNSS_GOV_CLOCK=cpu: that alone), 0.5 s windows,
  EWMA 0.3, x GNSS_CPU_SCALE. Behind (EWMA > 1 or a told gap within 2 s),
  every 2 s: acq_budget to 10 %, shed_second, shed_audit, and shed_order()
  (trim's gov_trim rank) released until need - saved <= need x GOV_FIT 0.7 /
  load (saved: the searches' measured CPU, cost_of() each), GOV_MIN_CH 5; the
  give-back: as many slots as (GOV_HIGH - GOV_ROOM - load) / (cost of the
  dearest x wall / CPU) allows, searches >= GOV_REFILL 0.4. Otherwise over
  GOV_HIGH 0.8: acq_budget x0.6 (governed whenever `Host::realtime()`
  says the input comes in real time - no longer also "not while the
  input's rate over the wall clock is over GOV_OFFLINE 1.05": that rate,
  the windows' own in / el averaged, read 1.05-1.07 on a live decoder that
  drains its pipe in bursts (Jensen), and on ce3f769c the Pi dropped 5.7 s
  of input in 15 told gaps with the governor blind for 30 s. The rate - now
  the input's EWMA over the wall's - only tells the backlog rules a test
  paced by another clock, --cpu-pace or --realtime X > 1)
  down to 10 %, then `shed_second` (sec_slots() 0: no L1C / L1S slots), then
  `shed_audit` (`prot_slow` PROT_SLOW 4: the protection checks slowed, never
  off - see *Protection floor* below), then over GOV_TOP 0.9 (or a told gap) one
  step per 2 s: max_ch = slots_used - 1 while a channel not in the fix holds
  one, then acq_budget 0, then max_ch - 1 down to GOV_MIN_CH 6 - trim() with
  `gov_trim` releases not-in-fix first (weakest), then the in-fix one with
  the least `fix_worth` (HDOP without it - HDOP, set_fix_worth() after each
  fix) per `cost_of()` (`sig_cost`: thread CPU per signal second, timed
  around each track() in step(), EWMA over 2 s of a signal). Under GOV_LOW
  0.65 for 2 s with no gap in 10 s, back in reverse - a slot only if load +
  the dearest tracked signal's cost < GOV_HIGH - GOV_ROOM 0.05. GPS_PROFILE
  prints each signal's cost and the governor's counts. Learnt ceilings
  (2026-12-16, follow-up): `gov_shed_at()` on every slot shed - a shed
  within GOV_RELAPSE_S 240 s of a give-back AND of the shed before is a
  relapse: what that give-back gave (`gov_gave`: GIVE_SLOTS / AUDIT / SECOND
  / SCALE) gets a ceiling - slots: min(from - 1, `gov_held_`, the slots in
  use when a level last stood GOV_HOLD_S 60 s with no shed / give-back; the
  give-back right after a cut starts from what the cut left, and that put
  High's ceiling at 6), the searches' scale: where that step started, the
  audit / second signals: kept off. Retried one step per GOV_RETRY_S 600 s
  (second, audit, scale x1.25, a slot), all lifted when `gov_cost_ratio()`
  < GOV_CHEAPER 0.7: each tracked signal's `sig_cost` over its own when the
  ceiling was set (not the mix: shedding the dear ones isn't a cheaper
  machine - a first version over the defaults lifted on that), x wall / CPU
  now over then (the starving neighbour gone). The searches' floor and
  refill are Normal's work at every level (`gov_min_scale()` = 0.1 x
  min(1, 1500 / budget)): High's 10 % of 5000 FFT/s was a third of Normal's
  whole budget. A load-driven cut (no told gap) goes to GOV_HIGH - GOV_ROOM,
  a told gap's to GOV_FIT (a new dear signal took High from 78 to 109 % and
  the cut to GOV_FIT released 11 of 17 channels, 5 in the fix). Spikes
  (item 7 of the follow-up): `gov_lag_` (the input waiting: + (l - 1) x
  each window's input, >= 0), `gov_over_n_` (windows in a row with l > 1),
  `gov_gap_ts_` (told gaps of the last GOV_GAPS_S 4 s, each InputGap::at
  once); persist = over_n >= GOV_PERSIST_N 6 or a new told gap with 2 in
  4 s - only then the slot cut (sized by min(l, the EWMA)) - since follow-up
  2 the BACKLOG decides, not over_n (below); behind but not
  persistent (a told gap, EWMA and window > 1, or lag > GOV_LAG_S 0.25):
  shed_second, shed_audit, and the searches x (GOV_HIGH - GOV_ROOM) / load -
  in proportion, not to the floor (the gate's QZSS sky, governed on a loaded
  desktop: de93a865 cut to 0 % / 40 % at 2 s and found J04 - L1C/B, narrow
  once J02's almanac gives its Doppler - at 107 s or never, 331-386
  searches instead of 556; now at 31-37 s as ungoverned) - nothing else;
  a cold start (no fix: `fix_worth` empty) with the searches cut (`acq_fair`)
  runs the second signals and the audit at half their rate (COLD_PROT_SLOW 2;
  a first version skipped both until the first fix: the QZSS spoofer's
  second J03 came at 45 s instead of 18 with no governor at all), from
  COLD_PROT_DELAY_MS 8 s after the lists' restart (`cold_t0_`; with none,
  a second search moved the passes' jobs to other samples: the roof's 45 s
  capture found G01 / G05 / G06 at G14's Doppler and S133-S137 at S139's,
  fix 8 / HDOP 1.6 for 10 / 1.1; now equal to 8.2 s, the same real
  satellites, the fix 10 / 1.1; the QZSS spoofer's J03 at 21 s), and High's
  step-down sheds those two before the searches; the
  step-down's slot trim also needs this window over GOV_TOP (not a spike's
  decaying EWMA); a relapse is learnt only with wall / CPU < 1.5. High
  (gov_free_scale() < 1): step-down scale to Normal's budget, then second,
  audit, then scale to the floor; give-back mirrors it. `Receiver::cpu_tight`
  (governor: scale < 1, slots capped, second or audit shed) makes
  victim_of's in-fix lowest-elevation path return none. Under
  GOV_FREE 0.35 the give-back waits 3 s after a gap (not 10) and the
  searches jump to Normal's full (`gov_free_scale()`). Cold start: the
  receiver's 6x (`cold_x`, ntrk < 4 or a list's first passes) is set by the
  governor once it has measured the searches' CPU per cost unit (`gov_unit_`
  from `acq_units`, charged at the four credit sites): (GOV_HIGH - the
  tracking's load) / the load of 1x, clamped 1-6 - a band / window change or
  a reset in the same process starts at what the machine carries (a warm
  switch back to L1 at 6x cost the Pi 3.9 M samples, "needs 103-108 %");
  a new process knows nothing and starts at 6x (its first cut comes 2 s
  in). Ungoverned (offline, `GNSS_GOVERNOR=0`) it stays 6.

  **Governor L / J / K (2026-12-16).** The Pi's "silent mass loss" (f68d3719,
  an undisturbed hour: C06 C08 E07 E29 G15 G20 G29 "lost" in one frame, the
  fix 13 -> 6, with no event) was the governor: the plugin's own log (the
  page's frames, digital/0/plugins/0/log) has "CPU 118 %: ... 5 slots" and
  eight "released: the CPU can't keep up" lines in that second, right after
  G20-L1C was acquired (90 ms per s); the decoder 0.5 s behind its input for
  one frame, nothing dropped. One window's overflow cut to the minimum, and
  the releases went to the debug log only. Now: (L) `persist` by overflow
  needs it in GOV_OVF_N 2 windows in a row (`gov_ovf_n_`,
  GNSS_GOV_OVF_N); a cut with no input lost takes the shortfall over
  GOV_STEP 0.95 of `lstep` = min(l, EWMA, GNSS_CPU_SCALE x lc / gov_share_)
  in one step (GNSS_GOV_STEP=0: all the way, as before), counting the
  second signals shed by it as saved (they go first); every channel end
  goes through `Receiver::end_ch(c, why, quiet)` - an event when its
  acquisition was told (acq_note empty), else the debug log - and step()
  checks it: a channel live before step() that is free after it, or holds a
  new start (`ch_gen_`), with no end_ch call is `silent_ends` and a debug
  line. Self-test S10 (the governor's trim to 5 slots, 40 steps with no
  input; mutants gov_release_silent, end_debug_only). (J) High's order: the
  searches to Normal's, the second signals, the searches to the floor, then
  over GOV_TOP a channel not in the fix, the fix's surplus over
  GOV_SURPLUS_CH 8, and only then `shed_audit`; a spike sheds the searches
  and the second signals, not the checks. The Spoofing check row's
  "reduced" is the slowed checks only (`prot_note`); the load, the
  searches' share, the second signals and the slots are the CPU fact row's
  ("62 % of real time; searches for new satellites at 40 %; 9 of 12 slots"),
  moved by 5 points of load / 10 of the searches or a change of stage; the
  debug log's "CPU N %" line only on a change of stage (no 30 s repeat).
  Re-probe (the gate's QZSS sky at machine load 20+ held 30 % for 79 s):
  `calm` (backlog < GOV_LAG_S, slope <= 0, no gap in 10 s) and load >=
  GOV_LOW: every GOV_PROBE_S 10 s one step back (the checks, the searches
  x1.5 to the ceiling, the second signals); High waits while it stays calm
  (`gov_probed_`), and sheds again once the backlog grows. (K) Admission
  (`Receiver::admitted`, room_for, start_channel, the re-take): a second
  signal, or a ranging one with ADMIT_FIX_N 8 in the fix, starts only if
  max(sig_cost, sig_cost0 - its first second, the pull-in) fits
  `admit_room` = (GOV_HIGH - load) / (GNSS_CPU_SCALE x contention), 0 while
  the backlog grows (load: the 20 s peak of the window load without the
  searches' share); kept out a minute it says so once ("GPS L1C: not
  tracked - no CPU room at this cpu setting ...", again only after a minute
  admitted). A lost channel's C/N0 under 10 reads "under 10 dB-Hz".
  Measured (this desktop, shared with other jobs - only runs side by side
  compare): the 200 s capture from cold at `--cpu-pace 2` (GNSS_CPU_SCALE 2,
  GNSS_GOV_CLOCK=cpu), 5c2a9496 -> this: the Spoofing check row "reduced"
  64 % -> 0 % of the run, CPU stage lines 27 -> 8, falls of > 2 satellites in
  2 s 2 -> 0, 295 -> 376 searches, the fix the same (12 at 180 s, first fix
  24 s, nothing dropped); at `--cpu-pace 3` "reduced" 87 % -> 0 %. 180 s of
  four busy loops on the decoder's core (starve.sh, two pairs on cores 6 / 8
  swapped): the core decided, not the build (dropped 12.3 / 4.7 s before,
  5.5 / 20.5 s after) - not proven either way here; the Pi run decides. The
  field's one-window cut is not reproduced here: a SIGSTOP stall at live pace
  with GNSS_CPU_SCALE 3-4 emulates the load, not the drain (the backlog
  drains at this desktop's speed), and the cuts it gave on the base were
  one satellite. The 200 s capture ungoverned: unchanged (14 / HDOP 0.78).
  **Starvation (2026-12-16).** The Pi under four busy loops on bdbddfec
  (u2_starve, a hot hour) cycled: a cut to 3-4 slots held for minutes (no
  fix: three systems need 5), then "CPU 13-20 %: searches 100 %" gave
  everything back at once, overload, drops, cut - every 20-30 s, 753 packets
  dropped. Reproduced here on the WALL clock (tools: starve.sh in the job's
  scratch - the 20-minute capture at `--realtime 1`, the decoder pinned with
  taskset to one core beside N busy loops for 180 s): `--cpu-pace` with
  `--pace-window` / GNSS_CPU_WINDOW (new: a window of N x dearer CPU) does
  NOT reproduce it - it scales every cost alike, while the CFS scheduler
  runs a thread that sleeps a lot at once: four channels under four loops
  read "CPU 14 %", and three slots given back at "CPU 33 %" took it to 90 %.
  Causes and changes: (1) the slot floor: the cut counted the data slots'
  channels in `keep` but trim releases only ranging slots - now `keep` =
  slots_used, chn never under GOV_MIN_CH 5, and neither the cut nor trim's
  governor victim (shed_order, `Receiver::fix_keeps_without`) takes a
  satellite the fix can't do without (3 + a clock per system left; one alone
  in its system takes its clock); (2) the cut takes the whole shortfall of
  this window and the last (min of the two: one stall's window is no step),
  at least 1 + the backlog's own measured growth - the model (CPU over the
  share) misses the time outside the decoder's calls (the host's reading,
  the scheduler's latency): a backlog grew 0.4 s per s while it read -0.05;
  GOV_STEP's partial cut is gone; the slope uses this window's share when
  lower than the smoothed one; (3) a fast stop inside the window
  (GOV_FAST_IN_S 0.15 s of input over GOV_FAST 1.3): the searches stop at
  once, and that window still over real time with the backlog growing cuts
  then (a stall gets them back at the window's end). The second signals go
  only with a window over real time without its searches (l minus the
  searches' share over 1), a told gap or the backlog at risk - since
  2026-12-17: a search's own last step trips the fast stop (an L1C search,
  0.4-0.55 s of CPU per input s in its window), and the fast stop's shed
  released the second signal that search had just found. On the Pi
  (e1_settled_4c7336a1) G13-L1C was acquired and released in the same
  second, searched again ~22 s later, 50 such releases in 21 minutes:
  the governor's own cycle (offline at `--cpu-pace 1.7`, ~53 % settled
  like the Pi: the same pattern, 11 releases in 20 minutes; with the rule
  none, every L1C / L1S kept once found, the CPU row 5.5 -> 4.2 changes a
  minute; live starvation unchanged - 4 loops: "no L1C / L1S" 0.49 s and
  5 slots 0.99 s after the step on both, 12.0 s of input cut against
  12.9 s). The Pi on 0f2cb56c (g1_settled) still released 6.5 per 10
  minutes: a PRIMARY signal's search step ("E29 acquired", "CPU 99 %:
  searches 0 %, no L1C / L1S") made a real backlog for a moment on the
  wall clock (0.25 s of CPU in one go) - the "backlog at risk" condition -,
  and High's ladder shed them on the smoothed load that stays over GOV_HIGH
  for windows after a spike ("CPU 88 %" 2 s after "E04 acquired"). So the
  second signals now go only once stopping the searches did not suffice: a
  whole window with them stopped (stopped_win, the slots' persist window)
  still over real time or its backlog still growing, and with no search
  CPU in it (under GOV_ACQ_QUIET 0.05: a step running when they stopped
  finishes in the next window - the Pi's 471.3 s, acq 0.60, backlog
  +0.19, then falling by itself); High sheds them only with that window's
  own load over GOV_HIGH. The traced Pi run (g1t_trace_0f2cb56c: 25 sheds,
  every one in a fast-stop or search-step window, the load without the
  searches 0.57-0.85; all by the backlog clause, one with no fast stop
  after an input pause) replayed under the rule: none still shed
  (`replay_sec`: the shed window and the next four judged; the caveat:
  the windows after each shed were measured with the second signals off,
  a little lighter than the rule would leave them). Cold start on the CPU
  clock: pace 1.7 / 1.4 no ceiling, no release; pace 3 one second-signal
  release and no ceiling in 300 s (fix minimum 9; 0f2cb56c learnt it at
  80 s, the rule without GOV_ACQ_QUIET at 122 s - either is acceptable on a
  machine that slow). The start-up's one told
  gap on the Pi (36.2 s, 0.49 s of input) was two PRIMARY acquisitions in
  one window (C06, J07: 1.05 s of CPU in 0.5 s) right after the start-up's
  give-back took the searches from 10 % to full in one step. The
  scaled CPU clock never shows a backlog; the decoder pinned to a core it
  shares with one busy loop (--realtime 1, ~50 % settled) does: 0f2cb56c 6
  second-signal releases in 10 minutes there.
  9b11a460 on the Pi (i1_settled): 0.7 releases per 10 minutes - of a
  receiver that mostly had nothing to release: a second signal in 4 of 16
  settled minutes. The churn had opened the admission by accident (each
  shed stopped the searches for seconds, the 20 s peak fell); without it
  the admission's peak counted the searches' own steps against the second
  signals - at a 50-60 % base no 20 s without a step over 0.69. Since
  2026-12-17 (a) a second signal is admitted against the 20 s peak of the
  window load WITHOUT the searches' share (`GovWin`: l and the searches'
  CPU per window; the first second's cost included, as before) - replayed
  over the Pi's 0f2cb56c GOVW lines (settled 180-789 s) the room for one
  L1C opens in 58 % of the windows (26 % with the searches counted), L1S
  in 80 % (43 %); at that load the admission's answer is one L1C (58 %),
  two in 35 %, three in 15 %; (b) High's ladder takes the searches to
  Normal's and to their floor first, then - with second signals tracked -
  stops them, and sheds the second signals only when a window with them
  stopped and no search CPU in it is still over GOV_HIGH (until then the
  second signals went before the searches' floor); (c) the CPU row says
  what the admission keeps out ("; second signals (L1C) waiting for CPU
  room"; "; no CPU room for more second signals (L1C / L1S)" with some
  tracked - dropped since: below) - shown once it has held 5 s, gone once gone 20 s (the
  admission's peak crosses often), never "the full receiver" meanwhile;
  (d) a second signal's turn given to a newcomer lost within
  SEC_TURN_PROVE_MS 20 s goes back (`turn_from_`: no SEC_AGAIN_MS wait for
  the one that gave it - the Pi's J03-L1S gave its turn to G08-L1C at 25
  dB-Hz, lost 2 s later, and sat out the run). The 20-minute tap on the
  CPU clock (a second signal tracked >= 30 s of the minute; the
  ungoverned run tracks one at a time too: SEC_SLOTS 1, the turns): pace
  1.7 - 9b11a460 3 of 13 minutes from minute 3 (and a ceiling), now 17 of
  17 (14 of 14 in a second run), no release, no ceiling, the searches in
  full (median), fix 11 / 13, the row's text 1.9 changes a minute (0.9;
  with the clause in the stage 2.4); pace 1.4 - 14 of 15, now 12 of 13
  and 16 of 17; pace 3 - a ceiling learnt as
  before, L1S (11 ms) in 5 of 7 minutes, the searches at 27 % (median),
  fix 8 / 11 (the 20-minute tap's own jamming burst at 901 s took the
  fix to 5 for 4 s at pace 1.7).
  0e8ea094 on the Pi (k2_bias, eeab5648, no outside load) overflowed the
  plugin's input three times, each within 0-2 s of a second signal's
  start: settled at "CPU 90 %: searches 0 %" G04-L1C gave its turn to
  J02-L1C (16 packets lost, told; the starved cut - its window began with
  the searches stopped and had two told gaps - took 7 of the fix's 13 and
  the L1C in one go); later three turns in 2 s (J04-L1S, G14-L1C,
  J04-L1C) on top of the searches' restart (74 packets); after a
  starvation one L1C at "about 110 %" (7 packets). What a start cost, on
  the x86 at --cpu-pace 1.7 (thread CPU): the aided deep pass's L1C
  search, 16 x 10 ms, one call of 163 ms; then start_channel's replicas -
  the data and the noise tables, two Bluestein FFTs of 10230 x 16 points
  each, 55 + 55 ms (the searches' PRN sweeps had pushed them out of the
  replica cache) - so the start's window read 1.1-1.4 x real time in 10 of
  19 starts of a 20-minute run, 2.1-2.3 x at pace 3 with a 0.6 s backlog,
  however calm the window before. A second signal never costs a ranging
  satellite since then, and its start no window over real time:
  (a) admitted only into a calm moment - the searches running, this window
  and the last under GOV_HIGH, no backlog - and one at a time: none while
  another is younger than SEC_YOUNG_MS 3 s, so the admission sees the load
  with the last newcomer in it before it judges room for the next; closed
  is closed for a signal not measured yet too (the first GPS L1C, the
  first QZSS L1C started into windows at 0.83-0.91 - "an unmeasured signal
  is admitted" - and a released QZSS L1C came back 1.3 s later); a turn
  is given only to one admitted now (start_channel asks admitted() before
  slot_for); (b) its search, governed, at most SEC_ACQ_K_GOV 4 x 10 ms
  (~16 dB after correlation at 30 dB-Hz; the Pi's were 35-46 dB-Hz), and
  counted as search CPU as before; (c) its replicas built ahead, one per
  acquisition call at most every SEC_WARM_MS 0.5 s, the searches waiting
  meanwhile (`sec_warm`), and kept: a noise correlator's and a second
  signal's replicas stay in a pinned list of their own (replica.cpp, 16
  entries, ~1.3 MB each) - start_channel then costs ~2 ms; (d) its first
  SEC_PULL_MS 1 s holds the searches (`sec_pull_until_ms`); (e) a window
  over real time WITHOUT its searches (or a told gap, or the backlog
  growing) with a young second signal releases it first ("released: the
  CPU can't keep up (just started - the second signals wait)"), nothing
  else in that window, and holds the admission GOV_SEC_NEW_HOLD_S 60 s;
  the other second signals go after it (a stopped-search window with no
  search CPU and no young one still over); the slots only once no second
  signal is left (`persist` needs !second_tracked()) - in a real
  starvation one window (0.5 s) later than before, when the second
  signals' shed came with the first cut; (f) the cold start's shed of the
  second signals judges the window without its searches (a search step
  at 1.35 x real time, 0.75 of it the searches', learnt the ceiling at 31
  s at pace 1.7). Forced on the CPU clock at pace 1.7 (scratch-only
  GNSS_FORCE_SEC_SPIKE: the window in which a second signal has just
  started gets a load step x3 for 1.5 s and two told gaps 1 s apart - a
  starvation by construction): 0e8ea094 shed the L1C and cut 6 ranging
  satellites in the next window; now the newcomer goes first, the others
  next, the slots a window later, as a starvation must. With the step
  tied to the newcomer's own life neither cut a slot unless a second told
  gap fell within GOV_GAPS_S of the forced one. The spoofing row's "(2
  gaps, 1 told by the host)" / "(4 gaps, 2 told)" on the Pi are right:
  the count runs from the decoder's start, the told ones are kraken_doa's
  drops of the plugin's input (one in the first overload, one more in
  the second), the others inferred from the antenna-off stretches' mass
  losses before them (>= 3 satellites lost within 2 s, no told gap just
  before: one in "off", one in "off5"). One second signal tracked and the
  others taking turns is the design's normal state (SEC_SLOTS 1): the CPU
  row says "second signals (...) waiting for CPU room" only while none is
  tracked and one is kept out for CPU, no "no CPU room for more". On the
  Pi's 18 settled minutes the turn stayed with the L1C candidates (G04 ->
  G14 -> J02 -> J04, 15 turns) and L1S was tracked only in minute 0-1:
  the one turn goes to whichever second signal a search finds next once a
  turn is due, by the slot design - not a refusal (no release or
  "waiting" for L1S).
  Known limit (eeab5648, the Pi settled): the searches trip their own
  spike every 25-30 s and ramp back (0 -> 10 -> 16 -> 20 -> 31 -> 48 ->
  75 -> 93 % -> full -> stopped again; 19.4 "searches 0 %" stage lines per
  10 minutes, 5.3 on 9b11a460), some right on a turn change: the ramp has
  no memory of where it last tripped (the candidate: hold one step under
  the last trip, probe higher every few minutes). The CPU row is honest
  about it: a governor that stops its searches and gives them back again
  (2 stops within 60 s) is shown by the share the searches GOT over the
  last 30 s - "searches for new satellites at about 50 %" -, the load
  that window's mean, 10 % steps with 15 (load 12) points of hysteresis,
  the numbers at most every 15 s, "the full receiver" from 95 % (kept down
  to 80 %); not while slots, the second signals or the checks are shed,
  nor once the searches stayed stopped 10 s (a held stop shows at once).
  Replayed over the Pi's frames (every text change counted; the share
  per window rebuilt from the stage lines and the row): settled 10.4 ->
  1.8 changes a minute; blind (k1, a stop every 2-4 s) 10.5 -> 1.5 and
  "about 60 %" (113 of 121 frames had read "searches at 0 %"). The load's
  10 % steps everywhere with 12 points of hysteresis (was 8): on the CPU
  clock the full receiver's load number alone changed the row 2.5 times a
  minute at pace 1.7 (50 / 60 / 70 % with the searches' steps), 0.9 with
  12 (pace 1.4 2.6 -> 1.2, pace 2.2 3.5 -> 2.0; replayed over the GOVW
  windows). The Fix
  row counts an ephemeris and health apart: "3 of 4 usable, 4 needed;
  R17 flagged unhealthy by its own message" (the Pi's G1
  window 3 said "3 of 4 satellites have an ephemeris" with all 4 having
  one); (4) the recovery (GOV_REC_*): after a starved cut one step at a
  time, each held 3 s (2 s with the load under 35 % and the CPUs idle),
  only where its measured cost fits under 75 % - the searches at 25 %, the
  slots (1-3 by the room for twice their cost, one while the CPUs never
  idle - three with their re-acquisitions took 20 % to 135 % in half a
  second; the last ones filled first or 8 s waited), the checks, the searches x1.5, the second signals; while the
  CPUs never idle (/proc/stat over the process's affinity, Linux; elsewhere
  -1: as idle) a step's cost is reckoned against the CPU per input second the
  cut carried (`gov_rec_share_`), not the low load a few channels show; a
  cut within GOV_REC_FAIL_S 30 s of a give-back doubles the wait for the
  next (10, 20, 40 s ... 320 s; back to 10 s a minute after a recovery ends,
  and the wait dropped at once when the CPUs idle again after a contended
  cut - the other work is gone).
  Known limit (2026-12-17, the Pi's 120 s starvation on 0f2cb56c): 17-19 s
  after the load ended the plugin's input dropped 0.49 s (one told gap)
  with heimdall and kraken_doa dropping nothing, the load figure 29-47 %:
  the give-back itself, as read - 3 slots, 3 more and the searches at 25 %
  within 10 s, each returned slot's re-acquisition and each search a
  0.25 s step of CPU, several stacked past the 1 s pipe on a Pi whose
  load figure lags them. Not proven offline (the dev machine was
  saturated by other work then: the recovery refuses "contended" and no
  staircase forms). Candidate rule: one give-back per window without
  acquisition work (the last step's search CPU under GOV_ACQ_QUIET).
  The re-probe and the Low rule stay out while it runs. The Fix row says
  "no satellite tracked now - the CPU can't keep up (the CPU row): locking
  again" (or "- locking again") within 30 s of a tracked channel, under the
  governor's trim or after a gap; the CPU named only with a measured
  shortfall - the load over GOV_HIGH or the backlog overflowing GOV_OVF_N
  windows in a row (one window over GOV_LAG_S and growing named it at
  "CPU 6 %" offline, the backlog 0 / 0.27 s window by window) - never for the
  cuts alone (2026-12-17: a retune's told gap and the fast stop's cut put
  "the CPU can't keep up" on the Pi's Fix row for 30 s after a band switch
  at "CPU 9 %", 10 frames, flapping) - the antenna's text only when the input
  shows nothing for 30 s; with nothing tracked since the searches started (a
  cold start, a band change) the row reads "none yet: searching for
  satellites" for their first 30 s (the Pi's L1 said "no satellite (an
  active GNSS antenna ...)" 0-4 s after a band change, its first satellites
  at 6 s). `--cpu-pace` now counts the plugin's CPU only (the
  host's reading and converting, ~20 %, is kraken_doa's live).
  Measured (starve.sh, 180 s of N loops from 300 s, the decoder alone on its
  core before - ~55 % of real time, the Pi's level; one run each, this
  desktop shared): 1 loop (2x, the Pi's 4-loop case) f68d3719 0 s dropped /
  fix min 9, bdbddfec 1.4 s / 7, this 0 s / 5, back to 12+ satellites at
  once; 2 loops (3x) f68d3719 8.9 s dropped and 8 s with no fix, bdbddfec
  15.8 s / fix min 5, this 0 s / 5, 1 cycle, back in 11 s; 3 loops (4x)
  this 1.4 s dropped (one gap 1.75 s into the step: the backlog reached 1.3
  s before the first window's cut), fix min 5, back in 31 s. With a loop
  beside it all along (2.5x after the step) f68d3719 18.7 s, bdbddfec 25.2
  s. The 200 s capture offline: the acquisition list identical to the
  integration head's (ungoverned).
  Pi on ab183212 (w3_settled / w1_starve, 2026-12-16): worse. (A) Settled,
  no load: in-fix satellites released 7-21 times per 5 minutes, the fix
  12-13 -> 5-6 eight times in 20 minutes, ~2 s after the 5-minute
  calibration bursts ("back to the full receiver", then "needs 103-105 %
  ... 5 slots") and after single L1C spikes: a fast stop and the
  whole-shortfall cut in the next window answered a transient with the
  floor. (B1) Under four loops the first cut went to 5 slots at "CPU
  73 %". (B2) every channel lost at once with no drop counted - heimdall's
  silent L2-raw set drop (sdr_pipeline.cpp: the drain recycles the oldest
  aligned set when the conversion worker is 16 sets behind; the 8091 header
  carried no count), an untold cut of 16384 x k samples; heimdall now counts
  them in the header (gnss-heim), kraken_doa tells the plugin a gap.
  Changes: a slot cut needs (1) a whole window measured with the searches
  and the second signals already stopped (`gov_stop_in_`), (2) THIS window's
  measured backlog growth over GOV_GROW 3 % per s (`gov_wgrow_`, not the
  smoothed slope that still holds the spike), (3) the input at risk: backlog
  over GOV_LAG_S and heading over GOV_BUF_S within the horizon - or told
  gaps twice in GOV_GAPS_S; (4) no backlog cut within GOV_BURST_S 5 s of
  input after a flagged calibration burst (`Receiver::cal_within`: every
  channel re-converges at once), only input lost. The cut keeps
  GOV_CUT_MARGIN 85 % of (1 - growth) of the CPU it kept up with (the told
  gaps' loss per second when one came this window), re-measured every 2 s:
  no jump to the floor. The ceiling on the second signals is said in the
  CPU row as the machine's state ("off: this machine can't hold them, tried
  again every 10 min"). Mass-loss debug line (`Receiver::mass_note`): at 3+
  satellites lost within 2 s, every one found again within 5 s - its code
  phase against the lost channel's grid, one cut N that fits them modulo
  their code periods (searched over multiples of the longest, 5 samples):
  16384 samples cut out of the 200 s capture at 100 s untold read "16 found
  again ... N = +16384.3 samples fits 16 of 16 - an input cut upstream
  (untold)". Here (this desktop at load 26-47 on 16 cores from other work:
  the "no load" runs had under 5 % idle in 80 % of their windows - the
  local numbers are no Pi proxy) side by side with ab183212, 180 s of 1 / 2
  / 3 loops: both dropped tens of seconds, much of it before the step (the
  machine's own load): in the step 19.0 / 60.4 / 74.3 s (ab183212) against
  7.8 / 69.8 / 77.9 s - no verdict either way; the Pi is the test. The
  self-test and the 200 s list unchanged.
  Pi follow-ups to bdbddfec (u1_coldhour, same commit): a second signal is
  admitted against the highest WINDOW load of the last 20 s (`admit_room`;
  since 2026-12-17 without the searches' share - the fast stop's notes, "9b11a460 on the Pi");
  the Pi's L1C pairs were admitted by the smoothed load and shed 0-2 s later
  in the window of a search job), a ranging satellite past ADMIT_FIX_N 8 in
  the fix against what the tracking leaves (`admit_room_rng` - the searches
  give way to it: the cold start's 8 / 10 / 10); a channel released or
  giving its turn in its pull-in gets its acquisition told with its end
  (the rows that vanished with no event at 749 / 933 s); the CPU row moves
  the load in 10 % steps, 8 points past the shown one (the searches' share
  as the governor holds it: its 25 % read "at 30 %"); a new stage (full / searches
  cut / stopped, what is shed) shows at once when it sheds more, a lighter
  one once the receiver has not been at (or deeper than) the shown stage
  for CPU_ROW_HOLD_S - then the current one, whatever steps it went through
  (56eb2c96 restarted the hold at every step: a starvation's staircase of
  give-backs froze the Pi's row 29 s at "5 of 12 slots"); the numbers keep
  their own 5 s rhythm. The stage is what the governor HOLDS: each part the
  lighter of the last two windows' closes, so a one-window stop is none
  (the Pi's row read "searches at 0 %" 6-9 s after a band change while the
  stage line said 100 %; replayed over the traced run's windows the row's
  stage changes fall from 40 to 23-28 per 10 minutes) - a fast stop, held for the rest of
  one window, is none: the row keeps the scale it holds -, a change
  of the numbers alone at most every CPU_ROW_HOLD_S 5 s (371 changes in 20 minutes on the Pi
  before any hold; until 2026-12-17 a new text waited until it had held 5 s
  unchanged, and under the Pi's 180 s starvation on 4c7336a1 - the load
  85-103 %, the searches 0 / 10 / 20 % - none did: 361 frames of "about
  50 % - the full receiver" beside "CPU 85-103 %: searches 0 %, 5 slots";
  072f2fed then showed a light stage at once too, and a spike's shed of the
  second signals, given back the next window, changed the Pi's row 1-3
  times a second on L5 at 10-30 %). The second signals are named for the
  band - its signals neither ranging nor SBAS (L1C / L1S on L1) - and on a
  band with none (L5, G1) the row, the stage line and the ceiling say
  nothing of them: the governor's shed is a no-op there, and no ceiling is
  learnt from it.
  The governor acts only where the input comes in real time:
  `Host::realtime()` (SDK; kraken_doa's host and its debug playback: true,
  the offline host: `--realtime` / `--cpu-pace`) - an offline file run is
  ungoverned and its CPU row empty. L1C's spike (the Pi: "CPU 136 %" in the
  half second after "J02-L1C acquired"): measured at `--cpu-pace 3`, the
  first acquisition of an L1C PRN is one search call of 217-233 ms plus
  125-133 ms building the channel's replicas (10230 chips x16, Bluestein) -
  the same PRN again 19-22 ms and 0 ms (the replica cache): a turn to a PRN
  outside the cache costs ~350 ms of this desktop's CPU in one step; the
  search slicing and a replica prefetch thread take it off the sample path.
  GNSS_SLOW_MS=N prints every call over N ms ("SLOW t what ms": track per
  channel, housekeeping, acquisition, push, step, pvt, osnma_tick,
  xsys+array, spoof.evaluate, outputs).
  What it found on the 20-minute capture (this desktop; a Pi 5 core ~3x
  slower, the pipe holds 1 s): single acquisition jobs of 120-290 ms - B1C
  pass 1 (K 3, 10 ms code: C13 189 ms, C20 159 ms), B1C pass 2 (K 16: C37
  159 ms), L1C / L1C/B pass 0 (K 16: 127-131 ms), NavIC (I10 128 ms), a B1I
  GEO (C01 128 ms) - one job per step, 0.4-0.9 s each on a Pi: K's cold-start
  drops; and one B1C epoch of 57-89 ms (C37 / C13 at 312.85 s, C37 at 906.85
  s) - the B-CNAV1 frame's GF(64) LDPC decodes in one go (nav_bcnav1.cpp
  frame(): up to three bcnav1_decode tries of 50 iterations; a failed try
  runs all 50), two in one step at 312.85 s: ~0.5 s on a Pi, the Pi's stall
  class at 463 s. The B-CNAV1 decode is now sliced (2026-12-16, below);
  the searches are not: slicing them (2026-12-16: one search's K blocks in
  pieces of at most 40 ms per step from a time bucket, the next job's
  replicas built on a second thread) held on the desktop (worst step 64 ms
  against 248 ms, nothing dropped) but on the roof Pi 5 the governor then
  released satellites that were in the fix with no load (17 in 6 minutes;
  with the bucket's rate set by the governor and one low-priority prefetch
  thread still 6, 10 satellites in the fix 44 s later, the quoted cost of a
  Galileo channel 112-115 ms per s against 48-54), and no desktop run or
  --cpu-pace emulation reproduced it - both commits were reverted. What
  stays unsliced costs a Pi some tens of packets at a first L1C / B1C
  acquisition (+56 at "G01-L1C acquired"), a told gap that the coast now
  bridges. A next attempt needs the Pi in the loop from the start (the
  prefetch thread did real work there - 15 % of the decoder's CPU time -
  and may cost the tracking channels their cache). A
  channel in pull-in shows no row and keeps none of its satellite's alive
  (the Pi on 98dcad69: J05 / G23 vanished in pull-in, E36's "lost" row came
  back as a pull-in and went "lost" again, no event); the 200 s capture's
  rowcheck 1 -> 0 rows ending without an event, its list unchanged.
  B-CNAV1 decode budget (2026-12-16): `LdpcGf64::begin` / `resume` run the
  same FFT-BP in slices (its messages kept in `LdpcGf64::Run`),
  `bcnav1_begin` / `bcnav1_resume` subframe 2 then 3; nav_bcnav1 queues
  each frame to decode (`jobs_`) and runs at most B1C_SLICE 8 iterations a
  receiver step, one B1C satellite a step (`B1cTurn`, a NavCtx state: two
  frames ending in the same step decode one after the other), its other
  polarity / its tail flipped as the next tries. Why no iteration cap or
  stall rule: frames that decode need 0-5 iterations on the roof captures
  (the 20-minute and the key-window taps: 238 + 225 converged subframes,
  231 + 210 at 0), but up to 48 near the threshold (bcnav1_encode through
  AWGN, 300 frames per Es/N0: at -2.5 dB 184 decode, their longest run
  without a new low of unsatisfied checks 30 iterations; a cap of 20 + a
  stall of 4 lost 33 of 173 subframes 2 at -2 dB, 50 + 12 lost 6 of 184
  frames at -2.5 dB) -
  every frame that decoded before must still decode, so the 50 stay and
  are spread instead. Proof of equality: 400 AWGN frames (Es/N0 -3..+1 dB,
  a quarter with 50-300 erased symbols): one call, slices of 1 / 3 / 10
  iterations and the code before give the same ok / iterations / bits (0
  differences of 1200). Measured with a per-call trace (B1CTRY, this desktop
  at load 30-50): the decode's longest call on the sample path 223 / 172 ms
  before (20-minute / key-window tap; 3 + 3 over 30 ms) -> 13.7 / 11.6 ms
  (none over 15 ms; a slice ~4.7 ms); B-CNAV1 subframes per satellite equal
  (C13 122, C37 116; C29 114, C30 111), first ephemeris equal (C30 76.69 s
  vs 76.68). gnss-b1c-sky, gnss-b1c-spoofer, L1-spoof-B1C (4 variants):
  the gate rows / verdict times / fixes as before, subframes per satellite
  equal, first ephemerides at most 0.15 s later (frames ending in the same
  step now decode one per step: the sky's six at 30.07-30.12 s). Selftest
  `ldpc_slices` (40 frames, slices of 1 / 3 / 8 / 10): the same results as
  one call, no call over its slice, every clean frame at >= -1 dB decoded
  as sent; mutants - no max_iter in resume, iterations counted per call,
  the messages restarted each call, subframe 3 cut short, no budget carried
  from subframe 2 to 3 - all FAIL. The CNAV-2 (L1C) LDPC is binary
  min-sum: a failed try 1.8-5.0 ms, a decoded one <= 0.4 ms - left as it is.
  Untold sample slip (2026-12-16): 16384 samples cut out of the 200 s capture
  at 100 s with the host not told - every channel "lost" at 101.6-102.7 s
  (with its event), 16 re-acquired by 104 s, no fix 102-113 s (data time and
  frame sync again), 6 satellites at 114 s, 11 at 116 s; the same on
  f68d3719, 44ca6702 and 5c2a9496 - an old weakness, not a regression. All
  channels slip by the same count: design (not done) - the inferred common
  step (Spoof's lost_samples / B') as one shared unknown: each channel's
  coasted code phase plus the slip mod its code period, one search over the
  slip (a few hundred candidates in sample steps: the prompts of the three
  strongest channels at each) instead of code x Doppler per satellite, then
  every channel re-anchored at once (t_epoch + slip, its nav decoder told a
  gap of the slip's whole epochs - the told-gap path of epoch()), keeping
  data sync and the fix. With heimdall's set count in the 8091 header
  (2026-12-16) the Pi's cuts are TOLD gaps: this re-anchoring stays the
  fallback design for a heimdall without it.
  Time handover after a told gap / burst (2026-12-16, designed, built,
  measured, NOT shipped): a satellite of the fix before the gap, found
  again after it by a new channel, gets its transmit time predicted - the
  last fix's receive time carried on with its drift (fix_.t_rx +
  age x (1 - drift / L1)), the satellite's range (Sagnac) and clock from
  its ephemeris, the result's sub-code-period part checked against the
  measured code phase within HO_TOL_S 20 us (6 km; the integer periods come
  from the prediction), within HO_MAX_S 60 s of a fix taken at most 10 s
  before the gap; GPS / QZSS C/A (LNAV, bit edges from it) and Galileo E1-B
  (I/NAV); the decoder shows "time predicted" until its own frame confirms
  it, a frame that disagrees by over 0.5 ms is a transmit time jump
  (time_jumps, a note) - `NavDec::predict_time` / `check_predicted`. The
  patch: job scratch w_rx2/tools/ho_patch.py. Measured on the 200 s
  capture with a told gap at 100 s: 5 s - 10 handovers, every prediction
  2.2-8.6 us from the code phase, all 10 confirmed by their frames, 0
  jumps, "no signs of spoofing"; 10 / 30 / 60 s - none (the fix was lost
  for over 10 s before the gap ended - the condition read have_fix_, and
  the gap's end was taken as its start: both corrected in the patch, not
  re-measured). Why not shipped: the fix did not come back sooner - after
  the 5 s gap the published fix held 7 satellites for 9 s either way, and
  with the handover one run published a 5-satellite fix (HDOP 19) for 3 s
  where without it 7 held: the predicted satellites (exactly determined:
  3 + two clocks, no RAIM) and the coasted ones did not join in one fix
  until ~110 s. And it is not needed for told gaps any more: the channels
  were lost because the coast ran at the wrong code rate (below); with the
  rate bias learnt a 5 / 10 / 30 / 60 s told gap loses 0 / 0 / 3 / 0
  satellites (9 / 20 / 19 / 17 before) and the fix holds 11-14 throughout
  (before: 6-7 for 9 s, or none for 2-4 s and 4-10 for 20 s) - nothing is
  left to hand over. Kept as a design for a loss of lock that a coast can't
  bridge; before shipping: the takeover scene started inside a told gap
  (w_alarm/tools/take3.sh with --gaps), the spoofer matrix unchanged.

  **Protection floor, backlog, coasts (2026-12-16, follow-up 2).** The
  governor may make protection slower, never absent, never silently.
  (1) The checks: `Receiver::prot_slow` (x4 while `shed_audit`) stretches
  the second-signal interval (SECOND_EVERY_MS x prot_slow) and the audit's
  refresh (AUDIT_EVERY_MS / AUDIT_SLOW_MS x prot_slow, one audit search per
  AUDIT_GAP_MS x (prot_slow - 1)); `shed_second` only frees the L1C / L1S
  slots (ranging surplus). (2) The searches are protection too: between
  GOV_LOW and GOV_HIGH the scale rises in proportion to the room left over
  the searches' own measured load (it held at 3-6 % with the load at 60 %),
  and with the searches cut every list gets its share of the budget
  (`acq_fair`: GPS's list no longer takes the whole). (3) shed_rank's order:
  not in the fix (weakest first), the fix's surplus (least HDOP worth per
  CPU second), then PROTECTION - one of the PROT_PER_SYS 4 strongest of a
  system with no satellite in the fix (the B1C spoofer's C07, the governor's
  first cut at 3x, was the one-direction check's only view of BeiDou) -,
  then the fix's own FIX_MIN_KEEP 5 most worth. (4) The Spoofing check row
  says what is reduced while it is: `prot_note()` appends "(reduced: the
  CPU can't keep up - searches at N % - a satellite or spoofer not yet found
  is found later, second-signal checks every X s instead of Y, satellites
  without a slot checked every X s instead of Y, a of b slots)". The
  Jamming row's monitor is never shed. Catalogue spoofers at
  GNSS_CPU_SCALE 1 / 1.5 / 2 / 3 (GNSS_GOV_CLOCK=cpu, streamed through a
  fifo - a looped scene's restart reads as a time jump), seconds to LIKELY,
  de93a865-era -> this: sbas-geo 31 / - / no / no -> 31 / 31 / 64 / 61;
  gal 24 / - / 75 / no -> 20 / 24 / 34 / 61; b1c 43 / - / no / no -> 28 /
  42 / 74 / not in 90 s (at 3x the 6 GPS channels + monitor are ~0.55 of
  the load, the B1C searches get 4-11 %: the CPU's limit, the row says so).
  Governor off all equal to 35fbdf1e (qzss 18, gal 20, b1c 18, geo 31 s).
  GNSS_GOV_BUF_S / GNSS_GOV_HORIZON_S override the backlog's 0.8 / 1 s.
  Not measured on a capture: C's churn (the Pi's 20 minutes are the test).
  prot_note() shows a reduction once it has held GOV_NOTE_S 5 s; the
  audit (shed_audit) has no learnt ceiling and is given back first. A
  second signal: room_for false while shed_second; given back only when
  `sec_fit` (the room over max(the dearest tracked, sig_cost[GPS_L1C],
  34 ms/s)) holds SEC_SLOTS. Near-misses (run_job): a PASS miss with metric
  >= NEAR_MT 0.85 x thresh and second_ratio >= NEAR_SR 1.2 (not
  xcorr_suspect) queues a copy of the job (`near_`, Job::near, NEAR_MS
  1.5 s, at most 8), run before the second signals on its list's credit.
  Pass-miss statistics of empty PRNs (debug print, governor off): the roof
  45 s capture metric / thresh p99 0.99, three generated Galileo skies
  0.88-0.96; second_ratio p99 1.25-1.34; both over the levels: 5 of 132,
  1-3 of 233-246 misses. 20 start offsets 50 ms apart (40 s), acquired in
  n of 20, before -> after: roof 45 s E07 / E08 / E14 18 -> 19, E30 7 ->
  12, E32 18 -> 15, C13 11 -> 12 (C13 is not reached by the B1C list in
  40 s in the others - its pace, not its alignment; one run had no
  Galileo slot: false GPS finds at 5x filled them); generated sky E29
  19 -> 20, E15 19 -> 19, the rest 20 / 20 both.
  Data slots: a channel that came in on a data slot and turned out no
  OSNMA sender (`data_slot` && !data_ch, not in the fix) is trim's first
  release - not a ranging satellite that had its slot first (the OSNMA
  scene's E08 pushed G30 out: first fix 9 / HDOP 1.6 instead of 10 / 1.4).
  **Data slots shrinking (2026-12-16)**: osnma_needs_data 2 -> 1 when the
  key and chain are held, data_slots() 2 -> 1, and trim() released the
  weakest data channel - on the key-window capture E27 (def) / E26 (cal), 45
  dB-Hz senders authenticated 0.3 s before, "released: fewer channels (cpu
  option)", never tracked again on 5c2a9496 / bdbddfec (no free slot, no
  victim): 3 authenticated, tags 249 / 259 instead of 269 / 290. Now a
  healthy channel in the surplus data slot loses only its `data_slot` mark
  (it counts as a ranging one) and the next round judges it with the
  others: OSNMA senders (osnma_need > 0, osnma_sender > 0 or unset) are
  the ranking's last resort, then a satellite of the fix goes after one not
  in it, and among the fix's the lowest fix_worth (HDOP without it - HDOP)
  goes - before that tier G14 (44 dB-Hz) went on the def run, HDOP 1.54 ->
  1.85 for the rest of the capture; with it G17: 700-1300 s def 12.97
  satellites (min 12), HDOP 1.63 / max 1.67; cal 12.95 (12), 1.61 / 1.72;
  33256406 12.85 (11), 1.62 / 1.88 and 12.97 (12), 1.62 / 1.75; 4
  authenticated, tags 281 / 294 (33256406 269 / 290). The reason names the rule (data_slots_why(),
  "more channels than slots", "a data slot's satellite kept for ranging -
  the least valuable goes"; the cpu option only when max_ch fell under
  trim_max_, its value when trim last found nothing over). A ranging channel
  trim releases is held (held_, as a slot rule's) - the re-take tracks it
  again when a slot is free. Self-test S11 (155 shrinks in 1200 skies, in
  the trials without S10 - it draws no random numbers, the skies stay S1-
  S10's): no healthy sender released while a non-sender ranging channel
  stays, no "cpu option" text, the slots add up; its mutants (no
  conversion, no sender tier, the old text) each fail it.
  Second signals (C): one past SEC_SLOTS borrows a free ranging slot only
  while SEC_BORROW_FREE 1 more stays free (slot_for and room_for alike -
  the Pi's G11-L1C was acquired and "released: fewer channels" 15 times in
  20 minutes), and a shed of the second signals within GOV_RELAPSE_S of
  their give-back sets their ceiling (retried after GOV_RETRY_S) - since
  2026-12-17 only once they were back (one tracked again after the
  give-back) and held GOV_SEC_HELD_S 10 s: with the fast stop no longer
  shedding them, High's cold-start order gave them back and shed them 3 s
  apart with none tracked between, and learnt a 10-minute ceiling at 11 s
  (offline, `--cpu-pace 1.7`).
  Backlog (E): live (wall clock, input at its rate), the wall time since the
  start minus the input's position (told gaps count as input), over its
  least, is the backlog; its slope = the window's CPU per input second over
  the thread's CPU share (CPU / wall per window, EWMA 0.3 per WINDOW - a
  1.5 s stall closes one window, four busy loops close every one) - 1.
  Slots go when slope > 0 and backlog + slope x GOV_HORIZON_S 1 s >
  GOV_BUF_S 0.8 (or told gaps twice in 4 s); with slope < -0.3 for
  GOV_DRAIN_N 8 windows the least is reset (a source's own delay is no
  backlog). Offline / GNSS_GOV_CLOCK=cpu: the windows' `gov_lag_` and a
  share of 1 (a slow fifo source read as a backlog held the searches at
  10 % for 90 s). A window bounded by the wall clock was tried and dropped:
  a stall's first block read as a load of 30.
  Coasts (D): an epoch coasted over a told gap or a calibration span runs
  on the carrier-aided code rate alone (`coast_aided`: chip_hz x (1 +
  Doppler / carrier), the DLL's last correction not carried). The key-window
  capture with --cal, pseudorange residual against each satellite's mean
  of the 10 s before, first second after the 1 s coast: max 66.5 m /
  median 20.7 m (G17 -66, G14 +47, E26 -32) before, 4.5 / 1.9 m after -
  noise level from the first fix after the coast, so no settle time is
  kept (keeping every channel out of the fix after a calibration burst
  would leave no fix at all). F: after a coast (`since_coast_ms` <
  COAST_GRACE_MS 3 s) a low C/N0 adds nothing to `low_ms`, no false-lock
  verdict, and the channel neither is judged nor judges a cross-correlation;
  every evidence window (C/N0, PLI, coherent sums) restarts at the coast.
  An offline gap train (6 cuts of 0.5-0.9 s in 8 s, 67 block cuts in 10 s,
  one 3 s cut) did not reproduce the Pi's mass loss with or without it
  (2 unrelated losses each, the fix 10-13 throughout): the Pi's train came
  with the decoder itself at 114-124 % - a live retest is the judge. Facts without
  a fix (`no_fix_why()`): healthy ranging satellites with an ephemeris
  against 3 + one clock per clock group - "waiting for ephemerides (N of M
  ...)" only while a tracked one has none; all have one: "too few
  satellites", on G1 with the window's 4 frequency channels named (the Pi's
  G1: R05 / R13 / R15, every ephemeris in 24 s, "waiting for ephemerides"
  for good); nothing tracked: L1's antenna hint, else the band's signals
  (NavIC L5: "NavIC is a regional system"). "Satellites" names the band's
  searched systems (`rx_.signals()`) and any other tracked - L5 said "0 GPS,
  0 SBAS". BOC side-peak
  correlators (VE / VL) run every SIDE_EVERY_MS 20 ms of signal, every epoch
  while side_n != 0 (E1 31.5 -> 25.0, B1C 39 -> 34 ms per s; the 200 s
  capture's trace and log unchanged). **Side-peak sums (2026-12-16)**: the
  run rule (|side_n| x pms >= SIDE_GUARD_MS 50 ms of wins in a row) needs 50
  single-epoch wins at QZSS L1C/B's 1 ms epochs (13 at E1's 4 ms, 5 at
  B1C's 10 ms) - ~0.8^50 at 35 dB-Hz: the Pi's J04 (QZS-1R, L1C/B) sat
  +142..+172 m off the fix for 20 frames after the 902 s calibration burst
  and again at 1180 s, RAIM objecting. Now also each checked epoch's powers
  are summed over SIDE_SUM_N 40 checks (0.8 s at the 20 ms check): a side
  correlator over SIDE_SUM_RATIO 1.6 x the prompt AND x the other side
  correlator (on a side peak the main peak's correlator holds ~4x the
  prompt, the other one - a chip from the main peak, where BOC(1,1) has
  none - less; an untold burst lifts all three alike: with the prompt test
  alone C37 jumped there and back at 600 / 900 s), at C/N0 >= 27; the run
  rule only at C/N0 >= SIDE_MIN_CN0 20 (a burst reads -4 dB-Hz).
  `GNSS_SIDE_START=+-1` starts every BOC channel on its early / late side
  peak, `GNSS_SIDE_SUM=0` the run rule alone, `GNSS_SIDE_TRACE` the sums,
  `GNSS_RES_TRACE` each fix's residuals. Started on a side peak: the roof's
  45 s capture E07 E08 E14 E27 E30 C13 off in 0.05-0.15 s (both rules
  alike); the QZSS sky with J04's L1C/B at 35 dB-Hz: off in 0.65 s - with
  the run rule alone never (+191 m for 80 s, left out of the fix). On the
  key-window capture (with `--cal`) and the 20-minute one no residual
  within 116-176 m for over 3 s before or after (the desktop never held a
  side peak there: the Pi's J04 case is its slower, 1 ms one); fix 14 / 13
  and HDOP at 300-1200 s the same, DSM-PKR verified at 622 s either way.
  The input's timing step across a told burst (2026-12-16,
  `Receiver::coast_step`): heimdall's bursts step the sample timing by
  -0.53..-0.76 samples - every C/A channel came out ~0.3 chip late, every
  BOC one on its peak's flank, and the side-peak run rule (5 wins at 10 ms
  epochs) moved some wrong and back within 0.2 s. Now the first
  COAST_STEP_EP 3 epochs after the latest `bad_` span (burst or gap, within
  COAST_STEP_MS 400 ms) sum each hard TRACK channel's DLL error (C/N0 >=
  COAST_STEP_CN0 33, at least COAST_STEP_N 3 channels); a median of at
  least COAST_STEP_MIN 0.12 samples with a spread (MAD) under COAST_STEP_MAD
  0.3 moves every channel's epoch by it at once (up to 3 times, the side
  counters reset) and the log says "the input's timing stepped -0.71
  samples across the calibration burst / gap of 1.1 s (every channel moved
  with it)"; the side-peak run rule needs SIDE_RUN_MIN 10 wins and decides
  nothing while a channel re-converges (`reconverging()`). Key-window tap
  (--cal, 800 s, flag past the noise): side moves 8 -> 0, satellite-seconds
  out of the fix 4 -> 0, |residual| max 20 / 7 / 8 -> 13 / 6 / 6 m; with
  the tail guard's scenes (tailrun.sh, 4 bursts, the flag 0 / 30 / 110 ms
  early): satellites out of the fix 2 / 3 / 3 -> 1 / 2 / 2, side moves 0 /
  2 / 2 -> 0 / 0 / 0, the worst C/N0 dip after a burst 9.0 / 8.0 / 8.0 ->
  2.8 / 2.7 / 2.7 dB; "no signs of spoofing" in all; the 200 s list and the
  self-test unchanged. The Pi: 35 side moves an hour on 4981f488, half 3.5-7
  s after a burst.
  The step was OURS (2026-12-16, later): it scales with the coast's length -
  a 5 s told gap put every re-acquired satellite -2.4..-5.1 samples off its
  lost channel's coasted grid (the mass-loss line), -0.8 samples per s; a
  2 s one -0.95. `coast_aided` ran the code at the carrier-aided rate
  alone, which is exact only while the sample clock and the LO share one
  crystal: heimdall's lag servo moves the sample clock alone (the
  resampler, ~0.3 ppm), and the DLL - proportional only - held that as a
  steady correction the coast dropped. The receiver now learns it
  (`rate_bias_`: -4 bd err over the aided rate of the settled channels at
  C/N0 >= 33, smoothed over 60 channel-seconds) and the coast applies it.
  The bursts' measured steps -0.53..-0.76 -> -0.15..-0.25 samples
  (coast_step stays, for the rest and a real step). That rest was the
  proportional DLL's own steady lag (-4 bd err holds the rate bias: ~0.2
  samples behind), which the coast keeps and the first epochs after it read
  again - the gate's exact cuts every 2 s (48 ms / 0.2 / 0.7 s) "stepped"
  -0.13..-0.26 after 29-30 of 30. coast_step now measures each channel's
  error against its `err_ss` (its ~1 s mean before the coast, held through
  the re-convergence), so an exact cut reads ~0 and only a real step moves
  the channels. Later the same day (the Pi: three lines -0.13 / +0.15 /
  -0.05 after one plain 0.04 s gap, its channels under 90 s old; the gate's
  48 ms cuts two lines of +0.00 / +0.02): err_ss averages only at the
  settled bandwidth (ms_track >= 3000) and a channel counts only past
  COAST_STEP_SS_MS 5 s of it (`ss_ms`); a move needs |median| >= max(0.12,
  3 x 1.4826 MAD / sqrt n); a span within COAST_STEP_MERGE_S 1 s of the
  last one's end is the same event (measured on, or none if that one is
  done); a line only for a net move >= 0.12, naming "the calibration burst"
  (flagged samples in it, `cs_cal_`) or "the input gap" (2 decimals). Gate
  trains 48 ms / 0.2 / 0.7 s: step lines 2 / 0 / 0 -> 0, the rest the same.
  Told gaps of 2 / 5 / 10
  / 30 / 60 s (200 s capture, cut at 100 s): satellites lost 3 / 9 / 20 /
  19 / 17 -> 0 / 0 / 0 / 3 / 0, the fix 14 / 14 / 13-14 / 11-14 / 12-14
  through and after them (before: 6-7 for 9 s after 5 s; none for 2-4 s,
  then 4-10, after 10-60 s); "no signs of spoofing" in all; the 200 s list
  and the self-test unchanged. Doppler bound: xcorr_suspect() first
  asks doppler_plausible(found - f_off, clock_hz, carrier, sys) - |found +
  clock_hz x carrier / L1| <= DOP_MEO_HZ 5500 / DOP_GEO_HZ 600 (SBAS) x
  carrier / L1, anything while clock_hz is NAN; self-test "Doppler bound"
  (200000 draws: oscillator +-3 ppm, its estimate +-50 Hz, the search +-300
  Hz; MEO up to 4.95 kHz, GEO 150 Hz; mutants: 4.5 kHz, 300 Hz, the clock's
  sign, no bound - all caught).
  The AUDIT (an array, a list with < 4 tracked): a satellite with no slot is
  searched anyway (half pass 0's blocks), found -> its per-antenna
  correlations over the rings (`acq_capture`, `AcqSig`) = its spatial
  signature, found again every 2 s (3 times) then 5 s within 150 Hz
  (`audit_mem_`, Job::AUDIT) - the one-direction test sees the spoofer of a
  system with no slot (B1C at Normal, Galileo at Low).
  Tracking per code period: FLL-assisted Costas PLL + carrier-aided DLL, hard
  chips or band-limited replicas (BOC(1,1), BPSK(2) at +-1.2 MHz), secondary
  codes (NH, CS25, L1CO, B1C / NavIC L1 overlays) synced from the prompts'
  signs and wiped, bit sync by energy; ONE false-lock watchdog for every
  signal (a pilot's secondary code that fits no phase, or C/N0 without phase
  lock: the carrier refined from the ring, moved by the 1 / 2T alias; a move
  starts the channel's 3 s cross-correlation check again -
  `Channel::xc_from_ms`: one landed QZSS J01 on a 57 dB-Hz G05's line, and it
  decoded G05's data); a C/A-family channel whose clock / orbit subframe is
  bit for bit a >= 18 dB stronger satellite's (`NavDec::dup_key`) or whose
  LNAV orbit isn't its system's (sqrt A: GPS 5100-5210, QZSS 6400-6600 -
  `NavDec::foreign_orbit`, not stored) is dropped as a cross-correlation
- Per system: GPS LNAV + L1C (TMBOC pilot masked, CNAV-2 LDPC: its orbit
  checked against the LNAV's, not in the fix); Galileo E1-B I/NAV (page sync
  confirmed 250 symbols on, CRC-24Q, GGTO) + E1-C CS25, the E20 false
  acquisition gate; BeiDou B1I (D1 + NH / D2 GEOs, BCH(15,11) by maximum
  likelihood, the BDS ionosphere, BDT = GPST - 14 s) and B1C (pilot loops,
  B-CNAV1 GF(64) LDPC, BDGIM, SIF / DIF health); GLONASS (`Rk+n` until string
  4 names the slot `Rnn` - row, talker, map point, spoofing entry re-keyed;
  the time of day lent between satellites; no ionosphere broadcast); QZSS
  L1C/A or L1C/B per satellite (LNAV + its pages, the alert flag = unhealthy),
  L1S (SLAS on the SBAS framing), L1C; SBAS (500 symbol/s K=7, preamble cycle,
  every MT decoded, MT9 / MT17 = the GEO's ephemeris / direction / map point,
  `sbas_corr` = DO-229 fast + long-term + grid to the GPS satellites, GEOs
  never in the fix); NavIC L5 (K=7, 0xEB90, MT7 almanacs, MT9 / MT26 time,
  MT11 ionosphere; DME / TACAN replies a kind of their own) and NVS-01's L1
  (searched only around its slot's Doppler once there is a fix)
- Fix: least squares at one receive sample, a clock unknown per clock group,
  Earth rotation, satellite clock + relativity + the signal's group delay,
  Klobuchar (else BDGIM / BDS / NavIC MT11), troposphere, elevation weights,
  5 deg mask, RAIM (6+), DOP, velocity + oscillator drift from the Dopplers;
  transmit times > 0.1 s from the others' (a loop seam, a takeover) left out
  until their next frame; the 10-bit weeks' era from Galileo / BeiDou /
  GLONASS or the trusted PC clock; the leap seconds from GPS page 18 at once,
  another system's once two satellites agree ("leap seconds assumed" before)
- Calibration noise: `kp::Host::calibrating()` (kraken_plugin.hpp, wire CAL
  11 - 10 until main took 10 for SECRETS on 2026-12-14 -, a byte before the
  samples when it changes; `WireHost::cal_`).
  kraken_doa: `DigitalDecoder::push(.., cal)` (Block::cal) -> Engine `cal_` ->
  `send_settings` sends W_CAL per runner (`cal_sent`); the data receiver
  passes `doa_is_calibrating() || doa_retune_hold_active()`. The receiver
  marks such samples `bad_` (epochs coast, the search block restarts, the
  monitor learns nothing). Plugins that never call it are unchanged.
  The tail guard (`cal_guard`, decoder.cpp, before the monitor and the
  receiver): heimdall's noise_source word trailed the samples at the
  burst's END (gnss-heim on the rig: 4 of 7 bursts' first clean-flagged
  packet still pure noise; a loaded Pi's L2-raw queue holds 16 sets) - after
  the flag falls the burst lasts while the block's power is over
  CAL_TAIL_DB 10 dB above the band's power (`tail_pw_`: outside bursts,
  follows a lower block at once, a higher one by 0.2 % per block), at least
  CAL_TAIL_MIN_S 14 ms (the decimator's smear), at most CAL_TAIL_MAX_S 300
  ms past the flag.
  Measured (tools tailrun.sh / burst3.py, the key-window tap, 1080 s, its
  4 bursts' edges found in the samples - noise 162.4216-163.4626,
  463.4790-464.5196, 764.5971-765.6372, 1065.7109-1066.7528 s, +32 dB; the
  --cal spans used before ended 13-37 ms after them, so no earlier run saw
  a tail - the flag's end set 0 / 7 / 30 / 110 ms before the noise's end;
  per run over the 4 bursts: in-fix satellites out of the fix in the 10 s
  after (1 s trace samples), side-peak moves, the worst C/N0 dip of a
  satellite in the fix):
  without the guard 2 / 17 / 17 / 48 out (the 110 ms tail: 13-14 of ~14
  satellites out at 3 of 4 bursts, fix min 6), 2 / 2 / 5 / 0 side moves,
  dips 8.7 / 14.7 / 15.6 / 23.8 dB - the Pi's picture; with it 2 / 4 / 3 / 3
  out, 0 / 0 / 2 / 2 side moves, dips 9.0 / 8.0 / 8.0 / 8.0 dB, the guard's
  line "its noise went on 110-117 ms past the flag" for the 110 ms tail
  (20-37 ms for the others: the decimation's edge). "no signs of spoofing"
  in all 8. Without a flag at all the guard does nothing: the 200 s list
  unchanged.
- Talkers (packets with `kp::Talker::cov`): a satellite = its prompt on every
  antenna over 50 ms of each second, whitened by the antennas' noise + jammer
  covariance (Rin^-1/2), the one eigenvalue above 1, its eigenvector
  de-whitened = the steering vector, cov = a a^H + 0.01 I (accepted at 6 /
  sqrt(epochs) over the rest; subtracting the noise instead put every
  satellite at a CW's bearing); id = the satellite - `G05`, `E11`, `C19`,
  `R09` / `Rk-2`, `J02` (an L1C/B one under its C/A number), `I10`, `S122` -
  label "GPS · az 160° el 20° · 41 dB-Hz", avg 10 s, kept 5 min (a re-keyed
  GLONASS name: `talker_forget`); a satellite on two signals reports its
  ranging one's (the second's signature goes to xsys); none for a satellite
  too near the zenith (option `zenith`, decoder.cpp `zen_holds`: kraken_doa's
  MUSIC steers the horizontal array in azimuth only, and a high satellite
  comes out at a wrong - often the opposite - bearing; held back, not marked:
  kraken_doa draws a bearing from the covariance whatever the label says;
  `talker_forget` on crossing. Auto: with the array's geometry fitted on the
  satellites - spoof.cpp's direction-check fit, 6+ above 10 deg, kept 5 min -
  per satellite where the azimuth-only spectrum of its direction on that
  array peaks > 10 deg off (`Spoof::azimuth_error`; a line array's mirror tie
  counts as right) or above 80 deg, unless its signature fits a horizon
  source >= 0.8 where the array tells them apart (`horizon_fit`: a spoofer's
  copy keeps its bearing); without the fit above 70 deg; else the option's
  elevation; before its direction is known (ephemeris / almanac) held while
  its signature is in phase on every antenna (|sum u|^2 / (M sum |u|^2) >=
  0.5 - near the zenith of a planar array: ~65 deg on the 0.08 m UCA; the
  regression's 10 s jammer scenes' satellites above 66 deg had read 160-185
  deg wrong; holding every one without a direction left those scenes with no
  satellite bearing). `zenith_of` (every azimuth at 1 deg) = every azimuth
  right up to: 5 x 0.08 m UCA at L1 66 deg, 0.12 m 40, 0.06 m 80 (cap), 4 x
  0.08 m 10; fact "DoA near the zenith"); the band's `Jammer`,
  `CW +150 kHz` (in a GLONASS window `CW on GLONASS k=-1`), `In-band signal`,
  `DME/TACAN 1176 MHz`, `Spoofer`. Map points (Plot on map, `sats_map`): each
  satellite's sub-satellite point, ONE per satellite (id = its talker and
  table row `J02`, also on its second signal alone; a second signal's own
  row `G05-L1C` / `J02-L1S` exists only beside its ranging one and has no
  point) + the fix
- The tracking tuner (receiver.cpp `trk_ant_`, `trk_order`, `trk_move`;
  2026-12-16): `push()` tracks `xs[trk_ant_]` (was `xs[0]`). The nulling
  needs that tuner in the array (`k0`), takes `e0` there and keeps its
  gain and phase. At the first covariance (`cov_update`) it is CH0 unless
  the strongest diagonal is > 2x CH0's. In `acquisition()`, with no array
  set and `trk_deaf()`, it moves to the next by power, round robin; the
  first such move is a note (`trk_said_`), every move a log line.
  `trk_deaf()`: no channel out of IDLE (probation included), `near_` empty,
  and the first list's `deep_epoch == trk_epoch_` - a pass at `pass >= 2`
  begun and ended in this epoch (`GNSS_TRK_ALL=1`: every list's; with five
  systems that is > 180 s: BeiDou's share hadn't reached even its 4 ms
  pass). `lists_` is in `Sig` order of the leaders, so the first list is the
  C/A family's on L1 (Galileo E1's with GPS / QZSS / SBAS off). B1I, G1 and
  L5 (NavIC) are bands of one signal each, so there it is that signal's own
  list. `trk_epoch_` grows with a move, a channel
  started and a pass's near-miss. (Until 2026-12-16 it was one pass of each
  list, any depth: on the weak-GPS sky, alike on every tuner, it moved at
  4.3 s, cleared `acq_buf_`, and the first fix came at 110 s instead of 46 s.)
  `GNSS_NEAR=0` turns off the near-miss re-search (a test switch). `set_array`
  moves it off a tuner the array leaves out, to the strongest receiving
  one (a note), and clears `acq_buf_`. The gate's dead-antenna variant
  (L1-spoof-all, CH0 + CH4 replaced by noise -8.5 dB) tracked nothing
  before. The roof capture with CH0 and CH2 swapped tracked nothing before.
  With CH0 alive the output is identical (decode time aside).
  A retune (2026-12-17; the page's Band option: the host retunes and calls
  reset()) keeps which tuners receive: `trk_home_` is the tuner of the
  last channel locked >= 1 s, and `Receiver::reset()` starts the tracking
  there (`trk_epoch_` anew, the note again); `ArrayRx::retuned()` keeps the
  judgement as a PRIOR until a capture on the new band (the Array row adds
  "as judged before the band changed"); `set_array(a, prior)` - a prior's
  set feeds the nulling and the monitor but neither moves the tracking nor
  stops `trk_deaf()`'s round (another band's antenna on another tuner).
  The roof Pi's L1 -> L5 -> L1 (one patch on CH0): L5's round left the
  tracking on CH1, the array was reset, and L1 went round four open tuners:
  0 tracked until 119 s, first fix 178 s. reset() also clears the
  ephemerides (`NavCtx::reset()`: eph, alm, iono / UTC): every band
  return waits for a full broadcast frame - the Pi's three L1 returns
  each took 39 s to the first fix with segments of 120 / 180 / 180 s (the
  same 30 s frame phase); keeping them while valid by toe is a later
  feature. reset() also clears `fix_worth`
  (the last band's fix: kept, a new band's satellites counted as past
  ADMIT_FIX_N in the fix - admission by CPU headroom, "found with no slot
  to track it" with every slot free, the cold start's protections off),
  `admitted()` / `room_for()` take any satellite while no channel is in
  use, and an audit find bumps `trk_epoch_` (the Pi left CH0 in the second
  its audit found G28 there). Offline (`GNSS_TEST_RETUNE=T:BAND:RF,...`: at
  input second T the option, reset() and the RF, as live; the 20-minute
  tap's CH0 as CH0 of five, CH1-CH4 open at -8.5 dB, L1 -> L5 at 150 s ->
  L1 at 327 s, the round then on CH1), seconds from the return to the first
  tracked / first fix / 10 tracked: 60 / 92 / 64 -> 1 / 32 / 11 (a cold
  start on that sky: 1 / 35 / 11); at --cpu-pace 2.5, governed: 155 / 188 /
  183 -> 1 / 32 / 13. Cold start, the D1 5-tuner / CH0 lists, the gate's
  trains and the burst scene unchanged.
- The array = the tuners that receive the satellites (`array.cpp`, 2026-12-16;
  README *Which tuners receive*). The roof Pi had one L-band patch on CH0 of
  a 5-tuner KrakenSDR in coherent mode, and that gave SPOOFING LIKELY
  ("17 PRNs from ONE direction, 1.00 alike": every whitened signature was
  e0), satellite bearings, "wideband noise / swept (chirp), coherent +1.7
  dB" (the open tuners' noise is 8-9 dB lower and the raw eigenvalues read
  it as a source) and anti-jam on. Each capture gives every tuner's own SNR
  of the satellite ((R_kk/epochs - Rin_kk x samples/epochs) / that), summed
  over satellites >= 33 dB-Hz, 60 s memory, against the best tuner. A
  tuner receives within -12 dB (out under -15; first decision after 4
  captures at -13.5). Until then every tuner counts and `spoof_.array_on`
  stays false. < 2 receiving = no array: `Spoof::array_on` false (spatial,
  direction, the in-band finding, talkers, xsys's two-signal signature),
  `Receiver::audit_array` false (no audit acquisitions), `set_array({})`
  (no power inversion, coherent J/N -99), the monitor fed antenna 0 alone,
  no satellite talker, captures every 10 s. >= 2: the monitor, the receiver's
  covariance / power inversion (q x q, the weights scattered back), the
  steering vectors and the signatures run on the subset. Talkers are
  padded back to m x m (`pad_talker`: zero cross terms, 0.01 x the mean
  diagonal). `Spoof::array_changed()` forgets every signature when the set
  changes. The coherent J/N (monitor, receiver) comes from the
  diagonal-normalised covariance: unequal floors read +1.4..+5 dB raw
  (cohsim), while normalised it is only the common part (a -40 dB leak reads
  -23 dB). The self-test `array_rx` draws 120 installations from the input
  envelope and must find exactly the antennas after 2 s and keep them 30 s.
  Its mutants are in README. On D1 (the roof Pi's 45 s 5-tuner 8091
  capture, open tuners -8.2..-9.2 dB, leak <= -56 dB) the open tuners read
  -32 / -35 / none / -43 dB
- Jamming (`monitor.cpp`, every 0.25 s, raw antennas): power over the learned
  floor, the antennas' eigenvalues (J/N without a floor), 1024-bin lines, the
  envelope's periodicity, kurtosis, clipping -> CW / narrowband / swept /
  pulsed / pulsed (DME/TACAN, L5) / wideband noise / in-band signal (a kind
  change after 3 evaluations); ⚠ JAMMED at J/N >= +10 dB or every satellite
  down >= 6 dB (the "⚠ JAMMING" event once per interference, when its J/N
  first reaches +10 dB: a jammer switched on inside a window is first seen
  weak - the playback's GLONASS CW entry had none in 1 run of 2); the verdict names the band's systems ("GPS / Galileo / BeiDou
  B1C / QZSS / SBAS band", "GLONASS window k -2..+1" - every window 1-4,
  self-test `monitor_band`; `band()` took only a band within 1.2 MHz of its
  centre, and windows 1, 3, 4 read "1598.906 MHz band" until 2026-12-16), the fact "C/N0 per
  system", a system with 3+ satellites tracked (SYS_MIN_N; B1C's 2 reached a
  5.5 dB median on the clean 20-minute capture, 3+ stayed <= 4.0), 2+ of
  them down, >= 3 dB more than the least hit named - "⚠ JAMMED" only beside
  a line or a J/N >= SYS_JAM_JN 0 dB, and no "(a jammer on that system's
  spectrum?)" hint without an interference any more - one with a lone satellite only when a monitor line lies in its
  signal's main lobe (`psd_rel`: a CW 1 MHz off L1 names B1C beside Galileo,
  not GPS C/A) - never under wideband noise. Anti-jam: lines (J/N > -8 dB, < 30 kHz)
  notched alike on every antenna (complex single pole, r 0.98; the covariance
  restarts with the notches), then power inversion (> +3 dB coherent J/N for
  1 s, off under -3 dB for 2 s, w = (R + 0.1 sigma^2 I)^-1 e0)
- One antenna's monitor (2026-12-16; README *Jamming detection*, "One
  antenna"). A real sky's power wander and bursts gave "in-band signal" and
  "swept (chirp), J/N -99.0 dB, every 568.9 us" events. The tests are now:
  the envelope LINE (`env_line`: Hann, peak over the median of its own +-40
  bins, ENV_LINE 60; real <= 25, the generated chirp / pulse 170-450 at J/N
  -6..-4; the old `env_ratio` > 5 stays for the DME test only); no kind
  without a line under JN_KIND_MIN -6 dB; with one antenna the excess of
  wideband noise / an in-band signal is the median of the window's 100 us
  block powers over the floor (`bpow_`, BLK 240), and the floor follows that
  median (`Pm`), not the mean: with the mean, a bursty sky's floor sat
  above its median and a -2 dB noise jammer under 25 bursts / s went
  unreported (the harness's one failure). An earlier try, "no kind
  when the kurtosis rose > 0.05 over the learned quiet floor's", lost a
  noise jammer of -3 dB on a bursty background in the harness (3 s late).
  The real kurtosis rises were 8091 +0.12..+0.41, tap p5 +0.07, generated
  noise -0.006..+0.005. Periodic pulses also count from a rise >
  KURT_PULSE 0.15 over `kurt_floor_` (EMA 30 s while |power| < 0.4 dB).
  One antenna: wideband noise / in-band under +10 dB start after START_N 10
  evaluations in a row (was 3: the held-out 20-minute tap capture read
  "in-band signal" / "wideband noise" eight times with it - runs of up to
  6 evaluations over -6 dB, 169 of 4719 windows; so START_N comes from all
  three captures now, none is held out). The evidence:
  `GNSS_MON_TRACE=1` prints every evaluation's readings on stderr.
  The thresholds' test is `plugins/gnss/tools/monitor_test.cpp` (its header
  has the build line and the envelope): random one-antenna inputs whose
  quiet windows' median power over the floor spans the captures' (harness
  p90 2.1 / p99 4.2 / max 4.5 dB with the 20-minute capture's swells of
  0.25-1.5 s at +1..+4.5 dB; tap p99 1.31 / max 2.42, 8091 CH0 0.61 / 1.73,
  20-minute tap max 4.54). None may give an event. Jammers (noise, pulsed
  J/N -4..+3 dB, chirps -5.5..+3) must give one within 3 s, named for their
  kind; weak chirps / pulses at J/N -14..-10 dB none (the old "J/N -99").
  72 cases pass. Mutants caught (failures of 72): the old env_ratio test 61, ENV_LINE 15 37, the mean in place of the median 3, START_N 3 22, START_N 6 2, START_N 14 8 (a noise jammer too late), ENV_LINE 400 2 (a chirp at J/N -5.5 named wideband noise), JN_KIND_MIN off 1 (a weak pulse at -12.6 dB reported). Real margins (the largest window's median power over the
  floor, calibration burst left out): 8091 CH0 +1.73 dB, its 5 tuners +1.91,
  tap +2.42, the 20-minute tap capture +4.54 (runs of at most 6 evaluations
  over -6 dB: START_N 10 holds those). START_N applies to one antenna
  only: on the generator's Galileo spoofer the array's coherent J/N sat at
  -5.7..-6.2 dB, and START_N delayed its "weak signal from one direction"
  finding, and the SPOOFING LIKELY verdict with it, from 20 to 24 s. The
  thresholds were set on the 8091 capture (D1) and the tap capture. No
  third independent real capture was kept out: the stand-in (tap CH0 + 4
  open tuners, mkarr) comes from the tap capture, so it is no independent
  check
- The gain change (monitor.cpp GAIN_*, 2026-12-16; README *Jamming
  detection*). The decoder hands the monitor the tracked signals' C/N0
  every 0.25 s (`Monitor::sky`, id = key * 64 + Sig, tracked > 2 s). When
  one antenna's kind without a line is about to be shown (since_ < 0),
  the reference is each signal's mean over GAIN_REF_S 3 s before the run
  (`run_t0_`, 2+ samples, GAIN_MIN_N 3 signals, else no check). Per signal,
  d = ref - latest and e = min(L, ref - GAIN_CN0_LOW 25), where L = 10
  log10(1 + 10^(J/N/10)). median(d) >= max(median(e) - 3, GAIN_CONFIRM_DB 2),
  or fewer than 3 signals left: shown at once. Once the samples are at
  least GAIN_SETTLE_S 1 s after the run began (a loss confirms from the
  first sample on), median(e - d) >
  GAIN_REFUTE_DB 3 means the gain changed: `floor_` = the run's median
  `Pm`, `kurt_floor_` relearned, an event, no kind. Otherwise the kind is
  held for at most GAIN_HOLD_S 2 s; with L <= 3 it is not held at all.
  Evidence: the field run's per-gain C/N0 table (median 43.3 / 44.4 / 44.4
  / 43.9 / 42.2 dB-Hz at 38.6 / 44.5 / 49.6 / AGC / 38.6 dB). On the clean
  20-minute capture, median d over 1-3 s ran -1.46..+2.59 dB outside the
  calibration bursts (`w_alarm/tools/skyd.py`, GNSS_MON_TRACE "SKY" lines).
  So a real jammer loses at most ~1.5 dB of its loss to the sky's
  wander: half the margin. `w_alarm/tools/steps.sh` (stepcap.py on the
  200 s tap capture): gain +3 / +6 / +10 / +15 dB at 100 s are relearned at
  102-103 s with no interference event; before, they read "wideband noise"
  or "JAMMING +17.4". Noise +3 / +6 / +10 dB and the ramp are reported at
  103 / 103 / 101 / 113 s, as before (a loss confirms from the first sample
  after the run began; only the gain waits for GAIN_SETTLE_S). A step under 3 dB
  of cost (the field's 44.5 -> 49.6 dB, +1.6 dB: "in-band signal -3.5 dB" for
  94 s) goes to the slow check (step_st_ 3, GAIN_SLOW_*): with L <= 3 and
  GAIN_SLOW_N 6+ signals averaged over GAIN_SLOW_REF_S 10 s before the run,
  after GAIN_SLOW_S 20 s the median of (ref - mean since run + 1 s) under L / 2
  (L from the run's mean power over the floor) relearns the floor without an
  event. A latest loss >= GAIN_SLOW_CONFIRM_DB 1.5 dB (and within 3 dB of L)
  shows it at once, and L growing past 3 dB goes back to the fast check; the
  kind is hidden meanwhile. `sky_` keeps 15 s. Evidence: `w_alarm/tools/skyd_long.py`
  (10-60 s medians: L1 20 min -0.81..+0.70 dB, B1I -0.37..+0.46, G1 3
  satellites -2.89..+2.80). `steps_small.sh` (stepcap.py, from 100 s): gain
  +1 dB SLOW at 120 s -> gain (D +0.34 of L 2.07), no event, Interference row
  none at 110 / 125 / 140 s (before: "in-band signal -2.4 dB" for good); +1.6 /
  +2 / +3 dB relearned at 103 s by the fast check; noise +1.5 / +2 / +3 dB and
  J/N +3 reported at 103 s, unchanged. The outer gate is `step_st_ != 2` (with
  `< 2` the slow state never ran: the first C2 build showed the kind as before). A gain
  change while an interference is already shown isn't checked.
  The shape gate (GAIN_SHAPE, 2026-12-16): C/N0 only confirms. `shape()`
  compares the run's windows with the SHAPE_REF 40 before it (SHAPE_REF_N 8
  at least, else "moved"): any window's envelope line > ENV_LINE or its
  flatness more than FLAT_SHAPE 0.05 under the reference median; over the
  run's windows after its first (SHAPE_N 3): the median kurtosis more than
  max(KURT_SHAPE 1.5, SHAPE_IQR 2 x the reference interquartile) over the
  reference median, the lowest kurtosis more than max(KURT_LOW 1.0, 2 x
  (median - lower quartile)) over the reference's lower quartile, or the
  median mean-over-median power more than max(DUTY_SHAPE 3 dB, 2 x IQR) over
  its median. Moved = interference (fast check: decided = 1; slow: state
  2); the gain needs sh == -1. Measured (`w_alarm/tools/shapedist2.py`,
  `shapelow.py`, GNSS_MON_TRACE): 20-minute tap, 3 windows vs the 40 before:
  kurtosis median <= +0.68, flatness <= 0.004 under, mean-over-median <=
  +1.58 dB, line <= 38; lowest kurtosis over the lower quartile: key-window
  tap (1100 s) p99 +0.41, max +0.80 (its own 3 s of bursts at 110-113 s),
  200 s tap max +0.37; real gain steps +1..+15 dB (stepcap.py) within those;
  the generator's pulsed J/N +10: line 16 000, flatness 0.135, kurtosis 4.47.
  Cause of the regression: the pulsed +10 dB scene's 6 signals lost 2-5 dB
  and one 24 - the median said "gain" (99a1897f / 5df39dcf); f68d3719 showed
  "pulsed, J/N +9.9 dB" at 5 s. The gate's one-antenna J/N table (w_gate
  `--only '^jn1-'`): every cell as on f68d3719 - CW at every J/N 5.0 s, chirp /
  pulsed -4..+10 dB 5.0 s, noise -4..+10 dB 7.0 s, the clean seeds none; the
  gate now has an expect row for each of those cells. The gain-step table
  (`steps_tab.sh`: gain +1 / +1.6 / +2 / +3 / +5.9 / +6 / +10 / +11 / +15 dB,
  noise +1.5 / +2 / +3 dB over the floor, J/N +3 / +6 / +10) is identical to
  the build before, line for line. monitor_test's shape cases (its header):
  gain steps +4..+15 dB must be relearned with no interference event;
  pulsed, chirp, band-limited noise and random noise bursts at J/N +4..+12
  dB, one signal losing 10-25 dB (the median says "gain"), must be shown
  within 3 s and never relearned (random bursts: never relearned - a floor
  as bursty as they are can't tell them from a gain). The build before
  failed 32 of 40; the shape gate passes 72 + 80. Mutants
  (`w_alarm/tools/shape_mutants.sh`, 40 shape cases): the gate off FAIL 31,
  no line test FAIL 4, FLAT_SHAPE 0.9 FAIL 8, KURT_LOW 50 FAIL 3,
  SHAPE_REF_N 100 FAIL 8; KURT_LOW 0.6 / 0.3 pass the harness but the
  key-window tap's own windows (+0.80) would read "moved"; the median
  kurtosis (KURT_SHAPE 50) and duty (DUTY_SHAPE 50) tests, SHAPE_N 1 and
  SHAPE_IQR 0 survive the 40 shape cases - kept as the principle's
  statistics, each measured on real data above (`shape_mut2.sh` runs them on
  the full 152)
- The rise (monitor.cpp CN0_RISE_*, spoof.cpp 8b "rise", 2026-12-16;
  README *More signal is neither*). The gate's one-antenna takeover
  (tko-a03-p10: every satellite replaced at 45 s by copies 0.3 chip off,
  +10 dB) read "Band power up 4.5 dB, but C/N0 down only -5.7 dB ... the
  receiver's gain changed" at 47.5 s: the fast check accepted any C/N0 at
  or above the reference as the gain and relearned the floor (the spoofer's
  power gone from every later J/N). Physics of a gain step G against the
  receiver's own noise q (after the gain) and the antenna's N: C/N0 moves
  G - B (B the band's step), at most 10 log10(1 + q/N) up, and >= B only
  with q >= sqrt(G) N. Measured on the field run's live switches
  (`w_alarm/tools/d3sw2.py` on d3_gain_58dee9e4, the sessions' files joined):
  38.6 -> 44.5 dB: band +1.7 over one floor (+0.8 -> +2.5 over it; read
  as +2.7 before 2026-12-17), the median C/N0 +1.4 settled (13 of 14 up;
  +1.8..+2.0 on the 3 signals that stayed through the switch's stall) - q
  = 1.2 N; 44.5 -> 49.6: +0.4; 49.6 -> AGC: -0.2. "C/N0 up" alone is no
  proof, so the rule is the band: the median rise >= max(CN0_RISE_DB 2.0,
  B). Spoofer copies add their own power: the sky sums to ~-6.5 dB of the
  noise, so copies +3 dB give B +0.9 with every C/N0 +2.2..+2.7 (tko-a03-p3,
  never a monitor run: its excess is -7 dB, under every kind), +10 dB B +4.5
  with +5..+6. The sliding detector (every evaluation, any m; `pw_hist_`,
  `sky_` 15 s): B = the band's mean absolute power (dB) over RISE_NOW_S 1 s
  minus its median over [t-12, t-3] (>= RISE_BAND_DB 0.5) - absolute, as
  first built over the floor a gain step relearned at 17.25 s read B +1.5
  against the signals' C/N0 +2.3 at 18.25 s (monitor_test's gain up with
  the C/N0 up 2.1..3: a flicker of "rise" after every such gain step; the
  floor_band mutant); per signal (reference >=
  GAIN_CN0_LOW 25) its 1 s mean minus max(mean over [t-6, t-3], median over
  [t-15, t-3]) - the median makes a stall's dip no rise (monitor_test's dip
  cases; the no_median mutant fails them); RISE_MIN_N 4 signals; no
  reference without RISE_REF_S 12 s of `sky_` (after a start). The gain
  check uses the same rule against the run's start (`rise_ref_`, fast and
  slow; B the larger of the excess over the floor and the absolute power
  over the lower of its mean 3 s and median 15 s before the run), and `rise_.on` refuses every gain while it holds (bnow >= the
  power before + RISE_BAND_DB / 2). Spoof flags "rise" (weight 1) while
  on and no gap straddles its finding (gap_class stream span 16 s; checked
  at the finding's time too, so a gap registered later drops it). The gain
  text says "C/N0 up x dB" for D < -0.05. Replay (`w_alarm/tools/risedet.py`,
  the detector on the pages' per-second rows, 74 logs of w_field, 34 000 s
  with 4+ signals): with B >= 0.5 dB the median rise <= +0.67 dB (p99
  +0.03), B >= 0.25: <= +0.70, any B: <= +2.57 (B -2.1: an interference
  ending); never >= max(2, B). Without the median and the 4-signal floor
  (`risereplay.py`, 3+ signals, the 3 s mean alone) recoveries after drops
  and starved input read up to +44 dB.
  monitor_test's rise cases (`./mt 0 0 40`, its header; PASS 40, the
  base monitor FAIL 39 - every "gain changed" with a C/N0 rise printed as
  "down only -x"): rises at once and over 4-8 s, gain steps with the C/N0
  up 0-2 / 2.1-3 dB / over a 0.5-1 dB band step, dips 0.5-1.5 / 3.2-4.2 s
  before a gain step (the near one reads as the dip's loss - JAMMING -
  in the base monitor too: either verdict allowed). Mutants
  (`w_alarm/tools/rise_mutants.sh`, 24 cases): caught - all off, the
  sliding detector off, one-sided (R >= 2 alone), no median in the
  reference, the gain not refused while on, the old text, CN0_RISE_DB 5
  and 1 (the small noise-limited gain steps); survive - the gain check's
  own rise test off and its band step over the floor only (every case the
  sliding detector finds first: kept for a run whose reference the
  detector's window has passed). A ramp over 10-20 s
  can be learned as the gain first (README *Limits*).
  The gate's one-antenna takeover inside a 30 s told gap (a03 / c05,
  +10 dB; `w_gate/out/tk_0f809f26`, traced `w_alarm/gs/runs/g30h`): the
  fast check at 32.50 s read R +4.28 / +4.23 against B +4.54 and learned
  the gain (its text's "C/N0 up 4.4 / 4.6" is D, against the 3 s mean;
  R's reference is the larger of that and the 15 s median); the sliding
  detector found the rise at 33.00 / 32.75 s (+4.85 / +4.57) - after the
  relearn, and the gap cancels the sign. Not fixed by a ratio, measured
  2026-12-17 (R / B): real gain steps on the roof Pi 38.6 -> 44.5 dB 0.82
  settled (+1.4 / +1.7 over one floor, 14 signals; 3 signals right after
  the switch 1.0-1.1, 8 signals 0.6), 44.5 -> 49.6 0.1-0.2 (+0.2..+0.3 /
  +1.5), 49.6 -> AGC ~0 (B +10.2), the generator's table <= 0, the page
  logs with B >= 1 dB <= 0.35; spoofers 1.04-1.13 settled (nogap / burst),
  2.3-2.7 at +3 dB, 0.94-0.95 at the gap's decision. 0.82 against 0.94:
  no threshold with a margin. What would: holding the gain decision while
  the median C/N0 still climbs (+0.6 dB in 0.5 s here) - not done.
- The antenna gone and back (monitor.cpp ANT_*, DEAD_DB 3, ANT_BACK_S 10 -
  replaced by BLIND_S below; 2026-12-17). The floor follows any lower power at once (`Pm < floor_`:
  halfway per evaluation) - a rule, so the bias tee off relearned it
  silently down to the dongle's own noise (the roof Pi's c3 round, bt_off:
  band +0.0, kurtosis 1.28, 0 tracked from 3 s). Back on: band +8.1 dB, the
  gain check's reference (3 s before the run) had no signals -> step_st_ 2,
  shown: "wideband noise, J/N +6.9 dB" for 840 s, through independent mode.
  Now `fl_hist_` keeps each evaluation's floor and tracked count (15 s);
  one antenna, the latest sky empty, and the highest floor any evaluation
  with GAIN_MIN_N+ signals had is DEAD_DB over the floor now: dead_, with
  `dead_ref_` = the signals' mean over the 3 s before the last such
  evaluation within 1 dB of it (the fall: the floor halves in one
  evaluation, the C/N0 decays over 1-3 s) and `dead_shape_` = the shape
  windows up to then. The next run with no gain reference goes to state 4:
  shape_ref_ = dead_shape_; D = the median of (level then - now) over the
  matched signals (GAIN_MIN_N+); D >= GAIN_CONFIRM_DB 2 or the shape moved
  -> shown; D < 2 and the shape the antenna's -> floor = the run's median,
  "The antenna's signal came back ..."; else hidden, until ANT_BACK_S from
  the run's start (shown). dead_ ends with a decision, or when signals are
  tracked again with no run (no step). A jammer on while the antenna was
  dead gives no satellites at their levels: J/N -2.3 dB costs 2 dB.
  monitor_test's antenna cases (`./mt 0 0 0 30`, its header: the antenna
  +5..+10 dB over the tuner with the roof's floor - short pulses at random,
  kurtosis ~2.6 against the tuner's 2.0; 16 signals, lost within 0.5-3 s,
  3 back 1-2 s after the return, the rest 5-20 s): 6 each of back / jammer
  +2..+10 dB / nothing back / pulsed +4..+10 dB / the gain down and up
  instead. The base monitor (4c7336a1): FAIL 6 of 30 - every "back" shown
  as wideband noise 2.4-2.5 s after the return (the Pi's fault). Now PASS
  30: back -> "came back" 2.39-2.49 s after the return, no interference;
  jammer shown 1.8-2.3 s after (base 0.15-0.32: over the dead floor it read
  J/N 10+ at once - held now until 3 signals are back; in the decoder a
  signal enters sky() after 2 s of tracking, so live ~2 s more); pulsed
  0.12-0.36 s (= base: the shape); nothing back 10.1-10.3 s (base 2.4-2.6:
  ANT_BACK_S from the step); gain down / up: no antenna line. A floor of
  rarer, stronger pulses (1000-3000 / s at +8..+12 dB: window kurtosis 3.5
  to 10.7) read "shape moved" for 1 of 6 backs - the shape gate's limit, as
  for gain steps. Mutants (`w_alarm/gs/am/mt.sh`, 15 cases): caught -
  DEAD_DB off, DEAD_DB 10, the C/N0 cost off, the shape off, the hold
  unbounded, the reference taken now (after the loss, not before the fall);
  survive - the shape reference left the dead floor's (the roof-like floor's
  kurtosis +0.6 is under KURT_SHAPE / KURT_LOW, so the tuner's own noise
  passes for the antenna's here; kept: a floor of strong pulses would not),
  dead_ not cleared by signals back without a step (no case reaches it).
  The existing suites unchanged: `./mt 72 80 0` PASS 152, `./mt 0 0 40`
  PASS 40.
- The antenna APPEARING (monitor.cpp BLIND_*, DEAD_REF_S; Receiver::search_again;
  2026-12-17). Faults: (1) the gate's 30 s dropout on the real 200 s
  capture (w_gate burst.py: receiver noise -6 dB for 100-130 s) read
  "wideband noise, J/N +1.1 dB" from 133 s to the end: state 4's shape was
  read BEFORE shape_ref_ became dead_shape_ - against the dropout's windows
  (quantized noise, kurtosis 1.45, against the sky's 3.05: "kurt med
  3.05/1.45") - the earlier surviving mutant "the shape reference left the
  dead floor's" was this; the harness' Gaussian tuner (2.0 against 2.6)
  never reached KURT_SHAPE. Now `sh` is read again after the switch. (2) No
  satellite tracked before a step (the bias tee off from the start, the
  Pi's journey on ad59290f: +7.7..+8.9 dB, "wideband noise, J/N +6.4 dB" from
  12.4 s, never ended in 600 s) went to state 2: shown. Now state 5 when
  the run starts with nothing tracked for BLIND_PRE_S 10 (`sky_t0_`,
  `last_trk_t_`: the cold-start jammer cells at 4 s stay state 2) and the
  kind is slow; state 4 without 3 reference signals back (or with them
  older than DEAD_REF_S 120: the sky moved) falls to the same test. The
  test (`appeared`): the latest sky sample after the run's start, BLIND_N 3
  signals at BLIND_CN0 40+ -> learned ("appeared" / "came back ... after
  every satellite was lost"), unless their power share of the step - mean
  C/N0 x max(n, BLIND_PROJ_N 8) / FS x r / (r - 1) - exceeds BLIND_SIG_DB
  -3 (the step is signal: shown at once). Shape in state 5: only a line or
  flatness under 0.95 (the kurtosis of the floor without the antenna says
  nothing). Shown at BLIND_S 60 with neither. The Interference row while
  waiting: `wait_db_` / `wait_s_` ("band power up 3.9 dB with no satellite
  tracked before it: judged when the searches have had their time (12 of
  60 s)"). Each entry into state 4 / 5 bumps `searches_again()`; the
  decoder calls Receiver::search_again (lists to pass 0, `empty` 0, the
  audit passes 0, `retry_at_` cleared). The slow acquisition after the
  antenna came was the scheduler's, not the verdict's: the real capture,
  antenna off 0-60 s, tracked satellites (SKY, by satellite) at +15 / +60
  / +120 s: base 7 / 10 / 17, the rule without the restart (ab1) 7 / 10 /
  17, with it 15 / 17 / 16 (12 in the fix at +60, first fix +24 s; the
  capture from its start 14 / 17 / 17, 10, +24 s); off 0-120: 4 / 15 ->
  12 / 17 (first fix +71 -> +54 s); off 0-180: 3 -> 11 at +15 s, the
  verdict at 186 s (before the restart its first signals found were 31-38
  dB-Hz ones and it was still waiting at the capture's end). The Pi's
  journey: 2 tracked at 8 s (44 / 42), 5 at 10 s (46 / 43 / 42 / 38 / 37):
  3 at 40+ by ~12 s with sky()'s 2 s of tracking. monitor_test's antenna
  cases now 11 kinds (`./mt 0 0 0 33`; its header): base FAIL 7 of 33
  (slow back 10.2-10.3 s shown, first use 2.5 s shown, a jammer + antenna
  at J/N +1.2 shown), new PASS 33 - back 2.39-2.49 s "came back", slow back
  (3 signals 12-30 s after) 21-25 s, after 300 / 1800 s off with the levels
  0-6 dB lower and half the satellites others 24.3-24.7 s, first use
  19-25 s, jammer + antenna J/N +1.2 / +5.3 learned (third strongest
  42.9 / 40.6), +9.1 shown at 60 s (35.9), blind spoofer (8-16 PRNs whose
  C/N0 sum to the step) 2.35-2.50 s shown, cold jammer (at 3-6 s, before
  any satellite) 2.38-2.46 s = base; nothing back 10.2-10.3 -> 60 s and a
  jammer over a sky-less antenna 2.5 -> 60 s: the rule's cost. Jammer,
  pulsed and back timings = base.
- The antenna appearing on one tuner of five (Receiver::cov_update /
  acquisition, decoder mon_one_ / MON_ONE_S, Monitor::step_waits, the
  floor held in states 4 / 5; 2026-12-18). The Pi's journey on eeab5648
  (one antenna on CH0, four open tuners, bias tee on after 120 s blind):
  - no line at all and no interference;
  - first satellite 90 s after the switch, first fix 171 s;
  - band power over the floor +8.6 dB at 5 s, falling to 0 by 72 s.
  There were two causes:
  - The tuner hunt (trk_deaf: the next tuner after a deep pass that found
    nothing) sat on CH2 for its whole pass, and search_again() restarted
    the passes there.
  - The monitor got all five tuners while no array was judged. Its power,
    kurtosis and spectrum are antenna 0's (CH0's: so it showed the +8.6),
    but its excess is the covariance's coherent J/N, normalized by each
    tuner's own power. An amplifier's noise on one tuner is no coherent
    source (-25 dB), so no kind started, no step was judged (BLIND_* is one
    antenna's), and the floor rose 0.2 dB/s "while it is noise" -
    swallowing the step in 45-60 s, as the Pi's row decayed.
  The harness is one antenna, so it never saw either cause.
  Now:
  - The receiver watches every tuner's power. While nothing is tracked and
    no array is judged, a tuner 3 dB over the tracking one takes the
    tracking at once and search_again() runs there (once per 5 s: the
    monitor's restart on the same step is skipped).
  - The round robin goes only among tuners within 3 dB of the strongest.
  - The decoder feeds the monitor the tracking tuner alone while no array
    is judged and nothing has been tracked for 10 s, until the array is
    judged and no wait is pending, so the one-antenna rule judges the
    step.
  - The floor no longer creeps while a step waits for the searches.
  Offline (tools/ch5.py: the real 200 s tap on CH0 after P s of noise
  8 dB under it, CH1-4 open tuners alike; the step reads +4.4..+4.5 dB):
  - The hunt left CH0 at 55.6 s.
  - P = 70 (the hunt on CH1):
    - base: no satellite in 200 s (the round robin never came back to
      CH0);
    - new: CH0 taken at 70.5 s, first satellite +2.8 s, first fix +24 s,
      tracked / in the fix 14 / 0, 17 / 11, 17 / 13 at +15 / +60 /
      +120 s, "The antenna's signal appeared" at 74 s.
  - P = 40 (the mirror: the hunt on CH0):
    - base: first fix +44 s, 4 tracked at +15 s, and "Interference:
      wideband noise, J/N +0.5 dB" at 49 s (the array's floor, then one
      antenna's once judged);
    - new: first fix +24 s, 12 / 17 / 17 tracked, 11 in the fix at
      +60 s, the line at 45 s.
  - P = 120 (the Pi's blind time; the hunt on CH2): base first satellite
    +95 s, first fix +152 s, no line - the Pi's +90 / +171 s; new +2.8 /
    +24 s, 13 / 16 / 17 tracked, 11 in the fix at +60 s, the line at
    124 s.
  - P = 300 (the hunt went round all five): base first satellite +69 s,
    first fix +102 s, no line; new +2.8 s / +24 s, the line at 304 s.
  - The capture from its start: first fix +24 s, 14 / 17 / 17 tracked,
    10 in the fix at +60 s - identical before and after.
  - A blind jammer (tools/ch5j.py: no sky, CH0 +6 dB at 70 s): base
    never; new "Interference: wideband noise, J/N +4.6 dB" at 131 s.
    Without the floor held it read +3.9.
- RAIM and a BOC side peak (spoof.cpp SIDE_*, RAIM_OK_M / RAIM_CLEAR_S;
  Channel::side_jump_ms / main_ok_ms; 2026-12-18). Four recorded cases,
  extracted second by second from the page logs (Spoofing row, the
  satellite's table row, its "off a BOC side peak" lines, 1 s frames):
  - the roof (9b11a460): E28, 11 s tracked at 31 dB-Hz, out of ONE fix at
    +126 m, off a side peak within 2 s - "suspicious ... (RAIM)" 15 frames;
  - the hour (2bb65121): E32 +75 m at 28-30 dB-Hz out of one fix, then
    lost 4 s later with no jump (a fading track whose code drifted, not a
    proven side peak); E32 +74 m out of one fix, off within 2 s - 16 + 15
    frames;
  - another hour (44ca6702): E29 at 31 dB-Hz, +61 / +68 m two fixes, off
    a side peak 4-5 s after the first; 10 s later +56 m, off in the same
    second - 26 frames;
  - the Pi's journey (eeab5648): E06, acquired 28 s before at ~34 dB-Hz,
    fading to 29: out at +60 / +91 / +69 m at 0 / 1 / 4 s, off a side peak
    1.9 s before and 2 / 6 s after the first, with PLL slips each time,
    back in the fix at 2-3 s; secondary code lost 14 s later - 19 frames.
  The residual is the full fit's, so the fix absorbs part of 146.5 m
  (56-126 m seen). The rule: a BOC outlier within side peak +
  SIDE_FIT_M 30 m on a channel tracked under SIDE_YOUNG_S 60 or under
  SIDE_CN0 35 dB-Hz raises no sign for SIDE_WAIT_S 5 from the outlier or
  from the guard's last jump, whichever is later. It is signed when the
  guard proves its main peak (the sums: sp_p over 1.6 x each side,
  main_ok_ms) after that jump and after this run of left-out fixes began
  while it is still out, or after the 5 s with no jump. A jump from
  SIDE_PRE_S 2 s before the outlier on gives a "Side peak" detail row for
  120 s. The run start matters for E06: back on its main peak between
  slips, the guard may prove it there, and that says nothing of the next
  slip. The first version (a settle of 1.5 s after the jump, the main peak
  counted from the episode's start) left E06's third outlier signed.
  The RAIM finding alone ends when its satellite is gone or in the fix at
  |residual| <= 30 m for 3 s ("not left out" alone flickered: a
  satellite 146 m off read 41-42 m in a fix of 3 Galileo satellites -
  left out, kept, left out again). With another finding the 15 s hold
  stays, so findings seen apart still add up.
  E32's lost track is held, not explained: it was gone inside the wait.
  A code lift-off on a young or weak BOC satellite that makes its guard
  jump would be held too; a spoofer's copies come stronger than the sky,
  and the other signs stand.
  Proof:
  - `spoof_side` self-test: the five recorded episodes replayed through
    side_fits / side_held at their fixes (E06 with its main peak taken as
    proven at 3 s, the worst case) - no sign; an established strong
    satellite pulled off: at once; a young weak one for good: 5 s; main
    peak proven while out at 0.8 s: 1 s; still out after the guard with
    the main peak proven at 2.4 s / never: 3 / 6 s; 300 m off and BPSK:
    at once.
  - spoof.cpp mutants, 7 of 8 caught by the self-test (fit 300 m, any
    satellite fits, no main-peak proof, the main peak from the episode's
    start, the jump not restarting the wait, wait 60 s, no wait); the
    young limit at 0 s passes it (every episode is also weak) and is
    caught by the generated case A below.
  - GNSS_SIDE_SLIP=<sat>:<s>[:<ms>][,...] (receiver.cpp: a channel put on
    its side peak at a time, the guard held off) on a generated L1 sky,
    base (2d9b213f's spoof + that hook) / new:
    - A, E12 (37 dB-Hz, 43 s tracked) held 2 s: suspicious 60-78 s / none;
    - E, E12 slipped three times (60 / 63 / 66.5 s, each held 1.5 s; the
      E06 pattern): 60-84 s / none;
    - B, held for good: signed at 60 / 65 s;
    - C, E11 (43 dB-Hz, 104 s, held for good, +41 m): identical, 120 s;
    - D, E24 (42 dB-Hz, 72 s) held 2 s: signed at 100 s both, the row
      ends at 118 / 106 s;
    - no slip: identical.
- The Noise floor row's coherent clause follows the antennas the monitor
  measured on (Interference::m), not the tuner count: on the Pi's blind
  journey it read "coherent source -99.0 dB J/N" in 107 of 120 blind frames
  (the one-tuner feed leaves coh_jn_db at its default). Under -60 dB it now
  reads ", no coherent source".
- Check 11 ("in-band signal", spoof.cpp `inband_sign`) and the array after
  independent mode (2026-12-17; c3 round, coh: back from independent to
  coherent, frames 1-17 s "a weak signal from one direction in the band
  (J/N -99.0 dB)" on a station whose array is 1 of 5 tuners). Two faults:
  ArrayRx::update for m < 2 sets known_ (one tuner, nothing to judge) and
  m_ stays 0 (add() never runs at m < 2), so back at m = 5 nothing reset it
  and the not-known branch (n_ < KNOWN_N: every tuner) left known_ true -
  array() true with five tuners, so the direction checks ran before any
  capture; and the monitor's state was still independent mode's last
  evaluation (one tuner: kind "in-band signal", coh_jn_db unset -99). Now
  the not-known branch clears known_ (array_rx self-test: one tuner, then
  five - not known; the mutant without it fails), Interference carries the
  m it was evaluated with, and check 11 needs in.m == m (spoof_inband
  self-test: a single tuner's evaluation read with 5 - no sign; 5
  antennas' at -3 dB - the sign; the mutant without in.m fails). Other
  sentinels that reach a text: monitor.cpp's texts print s.jn_db only with
  a kind (max of a measured excess and a line's J/N; a kind without a line
  needs JN_KIND_MIN); the anti-jam label needs coh_jn_db > -10; spoof's
  Jamming row needs a kind. No other -99 reaches a verdict.
- The GLONASS Hamming sign (nav_glo.cpp GLO_HAM_EBN0_DB 7, 2026-12-17).
  The roof Pi's G1 band round (one L1 patch, 0f809f26): "R16: 6..11 of its
  last 20 strings failed" from 335 s to the end of the auto window (R16 at
  24.1-29.2 dB-Hz then, lost at 270-280 s; 11 stayed as it recovered to
  32-34) and "R24: 8..11" at 180-214 s of window 3 (19.7-27.2 dB-Hz, lost
  187-200 s). The sign counted every failed string: Chase decoding failing
  in a fade, and strings the receiver erased (weak > 4: under half the
  epochs locked). SBAS's CRC hint already counts a failure only at Es/N0 >
  6 dB; GPS / Galileo / BeiDou parity and CRC failures raise no spoofing
  sign at all. Now each string's Eb/N0 comes from its 85 relative soft bits'
  moments (soft_ebn0_db, SBAS's estimator; on the generator within 0.1 dB
  of the truth at 3-10 dB), a failure counts only at 7 dB or more, and a
  receiver-erased string not at all. Noise on the generator (30 runs x 50 s
  each level, nav_glo's own stream): strings failed / failed AND counted at
  5 / 6 / 7 / 8 / 9 / 10 dB: 35.6 / 18.3 / 5.8 / 1.8 / 0.4 / 0.1 % and 0.3 /
  1.5 / 2.6 / 1.8 / 0.4 / 0.1 % - binomial 6 of 20 at 2.6 %: ~1e-5 per
  string. The G1 tap capture (150 s, R05 / R13 / R15): string Eb/N0
  medians 17.8 / 31.8 / 13.5 dB, one failure (R15 at 9.2 dB), 4 strings
  erased. No synthetic gate scene ever raised the sign (none codes strings
  wrongly; the gnss-glo-spoofer flags by direction / position), so the
  scenes it was made for are nav_glo's self-test (st_ham): every other
  string's check bits wrong at 30 dB-Hz - 12 / 24 failed, 5 hints (before:
  5); a 21 dB-Hz stream - 16 / 24 failed, 0 hints (before: 5); a 30 dB-Hz
  stream fading 300 ms in every other string - 7 / 24 failed, 0 (before:
  4); clean 0 / 0. Mutants: the Eb/N0 bound off, erased strings counted,
  the bound at 14 dB - caught.
- The C/N0-collapse verdict (spoof.cpp jam_, 2026-12-16; README *Jamming
  detection*). The median drop needs COLL_MIN_N 4 tracked signals, and the
  remark without interference COLL_HOLD_S 4 s (the roof Pi's G1 run, 3
  satellites at 33-52 dB-Hz: "C/N0 down 6.1-6.9 dB on every satellite" for
  2-4 s at 130 / 525 s; the 150 s G1 tap capture reads 6.7 dB, >= 6 dB for
  2.0 s, >= 4 dB for 12.8 s; random sets of 4+ of the 20-minute L1
  capture's 16 signals <= 5.0 dB, of B1I's 9 <= 3.2 - `w_alarm/tools/
  collapse.py` on GNSS_MON_TRACE "SKY" lines). "C/N0 down >= 6 dB on every satellite" makes ⚠ JAMMED only
  if the interference explains it (`drop_jam`): a line kind always does;
  otherwise drop <= 10 log10(1 + 10^(J/N/10)) + DROP_MARGIN 6 dB is
  required. The worst excess on the generator's jammer sweep was +3.4 dB
  (pulsed +5.7 J/N, drop 10.1). The sweep's ⚠ JAMMED rows before and after
  are the same: one antenna chirp / noise at +6 dB, pulsed at +3 / +6;
  five antennas pulsed at +3. The roof Pi's live 5-tuner decoder fell behind (the
  host dropped 0.2-2.9 M samples at a time without telling it). The false
  "wideband noise +1.7 dB" kind of the open tuners plus that collapse read
  "⚠ JAMMED: ... C/N0 down 15-40 dB on every satellite" at every mass loss
  (D2)
- Gaps and the spoofing / jamming checks (2026-12-16; README *Gaps in the
  input*). The decoder hands every gap `rx_.gap_within(60, &g)` reports
  (once per gap) to `Spoof::input_gap(t, told, coasting keys)` and
  `XCheck::input_gap(t, told, coasting groups)`; coasting = tracked since
  3 s before it. The rule is `spoof_impl::straddles` / `reanchor_ok`
  (gap_class: 1 = a fix's evidence - drift, systime, raim, resid, doppler,
  position, second, geodop, pcclock behind, every "m|x" xsys hint but
  xkp_back; 2 = a bit stream's over its span - sbas_crc 22 s, sbas_cycle 62
  (the module repeats it for 60 s), glo_ham 42, irn_sf_order 50,
  cnav2_lnav 20, osnma_absent / auth 62, together 42; 0 = live). Told:
  class 1 void for TOLD_FIX_S 2 s after the gap, class 2 if the gap lies in
  its span. Inferred: class 1 void from INF_PRE_S 3 s before until every
  coasting channel re-anchored (its transmit-time jump seen, its time
  decoded again - `NavDec::time_seen_t()` after the gap: any good frame, I/NAV's words
  0 / 5 / 6 only (its pages between kept the predicted time: Galileo read 0.807 s off
  GPS 21 s after a 0.8 s cut) - or lost; INF_FIX_S 32 s at
  most; `Spoof::coasting` keeps it out of the fix meanwhile), class 2 as told with 3 s of slack. Time steps:
  only the first forward step in an inferred gap's window, and later ones
  within 2 ms + 2 % of it (`InGap::anchor`; per-satellite jumps re-anchor
  `tj_base_`, the receiver clock's jump between fixes, xsys's time at the
  station once). xsys drops group-offset samples in a straddle window
  (per group: GPS 8, GLONASS 4, BeiDou 20, NavIC 14, Galileo 32 s, only
  for groups that coasted) and keeps its history, so a step across the
  gap is still found. nav_sbas: no GPS time from before a told gap
  (`gap_t_`). GNSS_PC_T0 (offline tests): a PC clock that runs with the
  samples. Runs (`w_alarm/tools/`, the final build):
  - `h5.sh` (told / untold cuts on the L1 tap, the 5-tuner capture, the
    20-minute tap): no spoofing / jamming verdict, no event. One row
    remains: z_untold (2211 cuts) read "wideband noise J/N -5.9 dB" for 1 s
    at 841 s, with no event (the monitor sees the cuts' splatter; not
    fixed).
  - `takeover.sh` (governor off): equal to 87ee43f9 to the second on all
    28 scenes; with pc on, 4-14 s.
  - `lost.sh`: clean. Under machine load 26 with too few satellites for
    the common-step test, l1_blk read "GPS time jumped +6828.83 us" once;
    it is clean when re-run.
  - `pcpace.sh`: behind 2.5 s kept and the catch-up stalls stay quiet;
    ahead 3 s and a replay 3 s late are flagged at 25 s. One run under
    machine load 26 read "-13.5 s" at 156 s on the stalls scene: a fix whose
    time had stood still since the capture's burst 13 s before. The
    takeover scenes' "+4 s" with the PC clock was the same thing (the fix's
    time stood still after the takeover, -1 s a second against the PC).
    Fixed after the merge: decoder.cpp hands `Spoof::pc_clock` only a fix
    whose GPS time advanced with `now()` since the last one, within 0.5 s
    over at most 2.5 s (`pc_prev_t_` / `pc_prev_gps_`, reset by reset()).
    After the fix, `take3.sh` (spoofer time +-3 / +-5 s, over the limit):
    pc on = pc off, LIKELY at +11..+15 s, the PC finding 2 s later. The
    28-scene matrix with pc on equals pc off. pcpace: flagged at 26 s
    (one fix later), the stalls quiet.
  - `replay.sh`: unchanged.
- Lost samples, the PC clock's lateness, a doubtful time (2026-12-16, after the
  roof Pi's starvation run on de93a865: "GPS time differs from this computer's
  clock by -2.0 / -2.4 s", "Galileo / GPS time jumped +6827.63 us between
  seconds" = one 16384-sample block, "C/N0 down most on GPS 35.0 dB (the
  others' up to 30.4 dB)"). `Spoof::first_sign` (run by the decoder before a
  fix's measurements are chosen, and by evaluate): 2+ channels' times jumped
  ahead by one step in the same pass, none otherwise -> `lost_samples(t, step,
  coasting keys)`: an inferred gap with `anchor` = the step and `pre`
  LOST_PRE_S 10 s (its cut was up to a frame earlier), counted for the
  "Input" fact (the last hour). The same from xsys's timing solution (each
  satellite's step within 2x its limit of the median, 3+; `take_lost`) and
  from the fix's clock with residuals within 3x the last fix's or 50 m
  (`Spoof::take_lost`); LOST_MAX_S 1 s. `tx_jump`: SBAS's "message timing"
  and (nav_glo) the time mark's move are steps of the messages on the
  receiver's clock - the other sign. `Spoof::coasting(key)`: a channel that
  coasted through an inferred gap / lost step and hasn't re-anchored stays
  out of the fix (decoder.cpp pvt). xsys keeps the latest anchor 45 s
  (`ANCHOR_S`: GLONASS re-times by string 1 every 30 s after its time mark
  is back). nav_bcnav1 / nav_d1d2: a frame / subframe off the running time
  without a clean SOH / header no longer leaves the running (predicted) time
  in the fix - `doubt_`: time_known false until a decoded frame fits it again
  or the next one says the same step (then it is the signal's jump); B1C also
  doubts when its secondary code is found again at another phase than the
  time's frame start. nav_glo: a string's Hamming result counts only once a
  time mark confirmed its alignment (a 20 ms cut failed 6 of 20 strings
  before the mark came back 8 s later). The other decoders take the decoded
  time at once (nav_lnav, nav_inav - sub-0.5 s steps silently - nav_irn,
  nav_irn_l1, nav_cnav2) or drop it (nav_sbas's message timing, nav_glo's
  time mark). decoder.cpp `note_lateness()` (before and after each block):
  the wall clock minus rx_.end() / FS, its least over the last hour in 10 s
  bins, reset by reset() (a retune); `Spoof::pc_clock(diff, t, late)` judges
  GPS behind by diff + late, ahead by diff. GNSS_PC_WALL=1 (with
  GNSS_PC_T0): a PC clock that runs with the wall from the first input -
  `w_alarm/tools/pacer.py` feeds a file at the wall's pace with stalls.
  Per-system naming: SYS_OTHER_MAX_DB 6 - only while another system's median
  drop stays under it. Tests: `w_alarm/tools/lost.sh` (untold 20 / 40 ms cuts
  - whole code periods: no satellite lost - and 16384-sample blocks on the
  real L1 / B1I / G1 tap captures), `pcpace.sh`. `Spoof::reanchor_ch`: SBAS's
  message timing says a step only modulo 1 s (a 0.8 s cut reads -0.2 s, a 2.5 s
  one +0.5 s - `< 1` s, not `< 0.5`: S139's +0.500 set the anchor and G08's
  +2.5 s re-anchor 28 s later read "GPS time jumped +2.5 s"): it
  never sets an anchor, fits one modulo 1 s, and establishes a lost step only
  when <= 0.1 s; across a TOLD gap a jump of at most TOLD_SLIP_S 10.5 ms
  (whole code periods: the coast's slip) decoded within its system's frame
  period + 2 s is the gap's. xsys's "no L1C" check rests while the CPU
  governor sheds second signals (`rx.shed_second`). A time jump (tjump, replay,
  clock, the sbas_cycle hint) counts - score, event, facts - only once
  JUMP_YOUNG_S 2 s old (`Check::counted`): an untold 0.8 s cut's SBAS jumps were
  decoded 0.4 s before the receiver lost its third satellite and inferred the
  gap 1.3 s later (the governor shedding): "SPOOFING LIKELY" for one second
- A frame's time and its erased symbols (2026-12-16; README *Spoofing*,
  the B1C bullet). The key-window tap capture without `--cal` gave "⚠ GNSS
  SPOOFING LIKELY (score 4)" at 1087 s: an untold calibration burst erased
  57 and 70 of C29's / C30's 72 subframe-1 symbols; the 15 and 2 left
  decoded to SOH words with MlResult::corr 0.6+ (best over the sum of
  |soft|: blind to erasures) - "transmit time jumped -810 / -1782 s", then
  replay (2) + tjump (2). Not a half-cycle slip: the SOH, PRN and NavIC TOI
  words inverted are no codewords (corr <= 0.385 against any). `fec.hpp
  word_clear(word, soft, n, amp)` = sum of clamp(soft, +-amp) x the word's
  sign / (n amp), amp = `typical_amp` (the frame's median |symbol|): an
  erased symbol counts 0, a too-strong one no more than a typical one.
  Thresholds: the SOH taken at 0.3, a first time / the TOI at 0.6.
  Measured (w_alarm patches/sohclear.py, toiclear.py): the key window's 112
  CRC-passed B1C frames read 0.827-1.000 (median 0.940), the two erased ones
  0.184 / 0.030; 23 L1C TOI words 0.847-1.000. Selftest `fec_word_clear`
  (30 000 random words: BDS SOH, L1C TOI, NavIC TOI): clean at Es/N0 >= 4
  dB clear >= 0.6 in >= 99 % (6840 / 6840), erased (21+ symbols),
  inverted and noise words never clear for a wrong value - except the
  L1C TOI inverted, which IS TOI ^ 256 (the 9th bit inverts the BCH word):
  nav_cnav2 takes a word whose complement's time is the running one as
  that ("CNAV-2 TOI read inverted"). Mutants: erasure-blind (soft summed
  unclipped over |soft|) FAIL 7054, no clip FAIL 278, threshold 0.45 FAIL
  799, 0.85 FAIL (clean 3879 / 6840). nav_bcnav1: the first time needs the
  frame's subframe 2 good and its SOH clear, a doubt confirmed only by a
  frame with subframe 2 good; nav_irn_l1 the same with its TOI. GLONASS
  needs nothing: its strings carry relative time (a weak string is ERASED,
  > 4 weak symbols), and a step must be said twice / by the others.
  Verdict side: `replay_step` - a replay needs 2+ satellites of one system
  that jumped by the same step (within REPLAY_SAME_S 2 ms); a lone one is
  "tjump1" (weight 1, "its frame misread, or one signal faked"). Selftest
  `spoof_replay` (20 000 random jump sets) and mutants: REPLAY_SAME_S 1000
  FAIL 4837, 0.1 ms FAIL 1461, one satellite enough FAIL 10 000.
  decoder.cpp system_times: a system's time off GPS's counts (systime,
  weight 2) only when 2+ of its satellites agree within SYSTIME_ALIKE_S 0.1
  s (their ranges differ: up to ~55 ms GEO vs MEO; the first value, 1 ms,
  lost the takeover matrix's sys_gal_m05s - a -0.5 s Galileo spoofer whose
  four satellites sat 2-5 ms apart: LIKELY +14 s became "suspicious"); one alone is left out of the fix until its next frames
  (nav->drop_time()) with an event. Results: the key window without /
  with `--cal` (1100 s): no jump, "no signs of spoofing", B1C subframes C29
  114 / C30 111 as before (with `--cal` 110 / 107 / C32 60), first
  ephemeris 76.68 s as before; with HEAD's nav_bcnav1 and the new verdict
  only, the jumps still come and the result is "suspicious" (tjump1), C30
  left out with its event, no LIKELY. A generated half-cycle slip scene
  (gnss_gen `--phase-step`: C19 53.40 s, C20 62.00, C12 71.80, G05 57.62,
  G12 21.30; w_alarm tools/pslip.sh): the build before said "C19: transmit
  time +630.0 s off the other satellites'" at 72 s, now nothing. The
  receiver could tell nav of a polarity turn it saw (receiver.cpp, not this
  change)
- Levels together vs noise (2026-12-16; README table "levels together"). The
  roof Pi on one antenna showed "the satellites' levels rise and fall
  together (r = 0.70-0.83): one path?" for 15.5 % of a cold-start hour (557
  frames, 10 stretches of 15-148 s, mostly with no interference remark) and
  0.8 % of another. Cause: C/N0 = signal / noise and one antenna has one
  front end - the band's power over the floor (the info row "Noise floor")
  wanders (40 s rms median 0.70 dB, p90 0.96 dB in that hour) and every
  C/N0 follows it: 1 s steps of the median C/N0 on the band power -0.79 dB
  per dB, r -0.88 (`w_alarm/tools/togreplay.py`, which replays the test on a
  page log's 1 Hz table). Not the governor: 503 of the 567 logged seconds
  were in its "full receiver" stage. `spoof_impl::together_r`: each level
  series and the power (Spoof::pw_, a second each from Monitor power_db,
  not in CAL) detrended and clipped like the levels; a least-squares slope
  per satellite within [NOISE_SLOPE_MIN -4, 0] taken out while the power
  moves > POWER_MOVE 0.2 dB rms; the result is min(r as before, r with the
  noise out). Replayed (r as before -> noise out, the most): the cold hour
  0.86 -> 0.43 (logged 16.0 %, replayed 10.2 % -> 0 %), the 44ca6702 hour
  0.74 -> 0.41 (0.8 % -> 0), s4 window 0.81 -> 0.42, u2 0.87 -> 0.46, 24
  other logged runs <= 0.65 -> <= 0.41; the key-window tap through the
  decoder (GNSS_TOGETHER_TRACE: "TOGETHER t n pw r raw" each evaluation,
  raw = the code before, exactly): "r = 0.72" at 1102 s on the base, 0.16
  now; r median 0.07 -> 0.02, p99 0.68 -> 0.29, max 0.42. So on one antenna
  the floor of r from the shared front end, with the noise out, is <= 0.46
  over ~25 h: the 0.7 needs no second sign. Selftest `spoof_together` (3000
  random 40 s skies a kind: weak emitters, a stronger swing, one path with a
  flat power or a gain step, a loud spoofer that raises the band with its
  levels, path + emitter, a gain step alone, a band power the levels don't
  follow): noise 0 left (1664 before), paths kept 4375 / 4388, path +
  emitter 1945 / 2287, r never raised. Mutants: no correction FAIL (1664),
  slope allowed positive FAIL (paths 3098), slope floor -0.5 FAIL (noise
  62), unbounded FAIL, POWER_MOVE 3 FAIL, no min() FAIL (r raised 1919);
  POWER_MOVE 0 survives (it only changes flat-power skies, by <= 0.5 %)
- Spoofing (`spoof.cpp`, `xsys.cpp`, the modules' hints; weights -> "no signs"
  0, "suspicious" 1-2, "⚠ SPOOFING LIKELY" 3+, held 15 s): one direction
  (|u_i^H u_j|^2 >= 0.9 for 3 satellites the ephemeris puts >= 25 deg apart -
  needs neither the array's geometry nor its calibration; members within 25
  deg of each other count as one; the audit's satellites by their
  acquisition's signature, 0.97 alike without an orbit, and with one judged
  against the fitted array like a GEO; satellites first tracked / found while
  a jammer of J/N >= +6 dB is on count only once their data decodes -
  `SatInfo::jam_acq`: a pulsed jammer with anti-jam off was acquired as
  satellites "from ONE direction", SPOOFING LIKELY), two signals of one PRN (a
  peak beside the tracked one, no cross-correlation, found again by the next
  search; not for such a jammer-born satellite), the fix
  vs the station (`pos_tol`; `spoof_impl::pos_tolerance`: max(pos_tol, 6 x
  HDOP x the range budget - 5 m CDMA, 50 m with GLONASS in the fix, its FDMA
  channels' code biases through this front end measured on the roof Pi: k
  +1 45-65 m above k 0, k -1 / -2 10-45 m below -, none beyond HDOP 10: a 4-satellite GLONASS-only fix
  at HDOP 18-45 read SPOOFING LIKELY 650 m - 2.4 km off for 225 s; self-test
  `spoof_position`), below the horizon (only by a healthy, fresh
  ephemeris), Doppler / RAIM (the finding skips a satellite whose channel
  is re-converging - `Channel::reconverging()`, COAST_GRACE_MS 3 s after a
  coast - and the residual rms leaves its residual out; the fix still leaves
  it out. Only the host opens that window: a told gap or a CAL sample; an
  inferred gap or lost step doesn't coast), transmit-time / clock jumps (whole seconds =
  replay; LNAV frame sync needs the HOW's subframe ID to follow its TOW + the
  t-bits 00, a jump confirmed by the next subframe), PC clock, C/N0 strong /
  uniform, levels together (steady tracking only, never near a gap of the
  whole signal or interference), an ephemeris without a new issue (like with
  like), an in-band signal, GLONASS channel vs almanac / tb / Hamming, L1C vs
  LNAV, B1C data / pilot sign, SBAS GEO direction vs MT9 (the array fitted on
  the ranging satellites) / Doppler / messages (each judged by its own
  Es/N0), NavIC subframe order, OSNMA. Across systems (L1): each system's time
  vs its broadcast offset (GGTO, BGTO / A0GPS, NavIC MT26 / MT17; QZSS = GPS
  time, not judged while GPS itself is suspect - GPS is named then) and its
  steps, between estimates of comparable quality only (`xsys.cpp` steps():
  each offset carries its standard error, SIG_RANGE_M 5 m or the residual rms
  x pvt's `isb_dop` from the solution's covariance; a step needs STEP_SIG 5 x
  the two levels' errors combined beside 150 ns and 8 MAD, the new fixes'
  error at most STEP_WORSE 2 x the level's, the level of fixes as good as the
  new ones; a remark from worse fixes ends when the offset is back on as good
  ones. The Pi on f68d3719, after a told gap train: "Galileo - GPS time
  stepped -211 ns" held 151 s from a 1-2 satellite Galileo at HDOP 4. The
  roof's 20-minute tap: errors 11-30 ns (median 12 / 15), deviations from
  the level's median at most 2.14 of them (p99 1.65): STEP_SIG 5 leaves room,
  and 5 x a good fix's combined error (85-100 ns) stays under 150 ns - good
  geometry's threshold is unchanged. Randomized test: `steps_selftest`, 400
  series; mutants caught: the comparability gate off, STEP_WORSE 4, the level
  of all fixes, STEP_SIG 0 / 3, the remark's end off); each system's own position (4+ satellites alone, 2-3 by their own
  clock; the station's height = the median of the good fixes', else free in
  -500..9000 m); ranges / time at the station without a fix; one satellite's
  two signals (code; Doppler only once the second signal's secondary code is
  synced (`SecCode::synced`): the Pi's "G11 ... Doppler -50 Hz apart" was an
  L1C pilot false-locked 50 Hz off, acquired at 48 s, flagged at 53 s, moved
  by the false-lock check at 53 s, its secondary code found only at 57 s; a
  coast keeps `synced`, and a false lock after a gap loses it only after 3
  failed secondary-code tests (no scene shows that case yet); the roof tap's 931 settled pairs: max 0.13 Hz;
  signature); L1C missing. A system arriving from
  one direction, with second signals or failing its own position / time
  leaves a fix of several while the others still give one (at the first fix
  at once when no height explains its spread)
- OSNMA trust model (`osnma.cpp`; `crypto.cpp` SHA-2 / SHA-3 / HMAC / CMAC /
  ECDSA P-256 / P-521): trust anchors = the compiled-in operational Merkle
  root (832E15ED...) + `osnma_root` (the next tree's before a renewal, a test
  chain's); a public key only through a Merkle proof against one of them
  (DSM-PKR), a DSM-KROOT only signed by such a key, TESLA keys and MAC tags
  only through a verified DSM-KROOT; a PKID floor per root (no going back);
  the engine in `NavCtx::kept_state` (survives a reset / retune). The coarse
  time (TESLA's 15 s rule): the PC clock (`pc_clock`, NTP) or an
  already-authenticated Galileo fix; `osnma_cold_start` takes the receiver's
  OWN GNSS time (no NTP, recordings - OSNMA then can't catch a replay). A
  satellite is authenticated by an ADKD 0 tag for its ephemeris in use within
  180 s (ADKD 12: 480 s); a failed tag, TESLA key / MACSEQ / DSM failures
  weigh 3 (in a MACK whose NMAS says Don't use: a note); an unknown Merkle
  tree is a FACT ("not in osnma_root (renewed?)"), not a finding; "OSNMA
  absent" only after it was received (stripped: 1 for 10 min, then 2) or with
  a chain in force and nothing authenticated for 5 / 12 min while TESLA keys
  arrive or the OSNMA fields are WITHHELD (pages received, CRC-valid, their
  field zero on >= half the satellite sub-frames of 5 min - `Summary::
  sf_withheld`, fact "OSNMA withheld": a spoofer zeroing the key's last page
  everywhere stops the keys and the DSM-KROOT, so neither "no keys" nor
  "stale" excuses it then; genuine Galmon pages: at most 8 of 39). A chain
  expires after 15 min of headers with another CID (`hdr_last_T - last_hdr`),
  not 15 min without OSNMA; a verified DSM-KROOT repeat re-applies a chain
  that is gone (`has_chain`) - before 2026-12-16 a sky with one OSNMA sender
  lost the chain for good ("stale · chain -1" with tags verified). The
  "OSNMA" fact says what it waits for, with progress (`Summary::kroot_blocks /
  kroot_nb / kroot_wait_pkid / pkr_blocks / pkr_nb / sv_osnma_10min /
  osnma_sf`): without a key, the next DSM-PKR window (30 min every 6 h from
  00:00 GST, [SIS] 5.4) and the time left. `sends_osnma(ctx, prn)` /
  `osnma_needs_data(ctx)` (nav_inav.hpp) are for the receiver's slot choice.
  A new IODnav after an authenticated one is "re-verifying" (`Inav::rev_`,
  `sat_auth` value 2, REVERIFY_S 240 s; counted apart in the fact, never as
  authenticated; ~95 s per data set on the roof), and the log carries every
  state change after the first (a lapse with the same data after
  LAPSE_LOG_S 30 s, its return always, routine re-authentication once per
  10 min per satellite).
  A verified public key doesn't survive a process restart: the SDK has no
  state store (README *Limits*, a possible host feature)
- Generator `tools/gnss_gen.cpp` (+ `gen_<sys>.hpp`, one translation unit
  including the plugin's sources; prebuilt into tools/build by the Windows
  plugins Makefile): `--sky NAME:az:el[:cn0]` (orbits built through those
  directions with each system's constants - bearings known wherever the
  station is), `--const`, `--band`, `--add L1C`, `--jammer
  cw|chirp|noise|pulse`, `--spoofer` (`--spoof-sys`, `--no-genuine`,
  `--genuine-until` = a takeover, `--spoof-dt-us`, `--spoof-no-add`),
  `--gal-osnma` (a TEST chain: test P-256 key, 16-leaf Merkle tree, root
  776532CE...BA87) + `--gal-osnma-forge tag|nav|key|kroot|replay|strip`,
  `--sbas-err` / `--sbas-mt0` ...; cu8 of every antenna + sidecar
- Catalogue (`tools/testsignals.json`, 22 entries, `pc_clock` 0): GPS
  open-sky / cw-jammer / chirp-jammer / spoofer, SBAS sky / spoofer /
  geo-spoofer, GLONASS open-sky / cw-jammer / spoofer, B1I sky / spoofer, B1C
  sky / spoofer, QZSS sky / spoofer (its J02 at 60 deg: no array fit there,
  so the zenith rule's 70 deg default would hold it), NavIC L5 sky / spoofer + L1 nvs01 (made
  for Auckland: its slot must be up at the fix), Galileo osnma-sky (200 s on 3
  antennas - 5 would be 5.8 GB, over the cache's 3 GB) / osnma-forgery (260 s
  on 2 antennas - the playback's minimum -, E01's data forged: tag failure +
  SPOOFING LIKELY at 131 s offline, 131-192 s through the pipeline - a
  satellite found late gets the DSM blocks a 90 s cycle later -, the genuine
  six authenticated) / spoofer. Bearing rows only for satellites below the
  zenith limit of the entry's array
- UI (kraken_doa.html): `GNSS_SYS` (letter -> system, list order, colour),
  `gnssSat(id)`, `rdfIsGnss`; `rdfKind`: a satellite id -> `gnss` (icon `satellite`, also in the map search),
  `DME/TACAN ...` -> `beacon` (`antenna`), the rest `jammer` (`warn`, the Spoofer too);
  `rdfListKind`: a list of only the gnss plugin's talkers keeps the
  satellites' columns (Satellite / System · direction · C/N0 / Captures; Dist
  + Δ pos from the sub-satellite points) and order - `RDF_SORT_KEYS.name`: by
  system (GPS, Galileo, BeiDou, GLONASS, QZSS, NavIC, SBAS), then number
  (GLONASS slots before the unnamed Rk channels), its jammers / spoofer / DME
  after; the name cell's system letter in the system's colour (tip "GPS
  satellite G05"); the gnss plugin's jammer / DME talkers count "reports";
  `rdfMapPt`: a satellite on its second signal alone finds its `G05-L1C`
  point (plugins before 2026-11-16; now that point is `G05`); map:
  `mapGnssSat` = a satellite glyph (body the VFO's colour, panels the
  system's), `mapGnssDup` hides a second-signal point beside its
  satellite's own (older plugins - the plugin no longer sends one), altitudes >= 100 km in km; `mapFitAll` takes the shortest
  longitude arc (from New Zealand the sub-satellite points east of 180 deg
  made the fit the whole world)
- Tests (job scratch 76ba0268 `.tmp` of the worktree; the numbers in the
  README's *Tests*): self-tests (`GNSS_SELFTEST=1`: every code's ICD check
  values, every codec's round trips / test vectors) 0 failed; independent
  references - gps-sdr-sim (fix 1.5 m), the verifiers' own Python generators
  per system, bladeGPS (GLONASS / B1I / Galileo ephemerides = the RINEX; its
  pseudoranges carry its own bugs), the GSC OSNMA test vectors (all 18
  configurations: 0 failures; revocations / alerts: 0 authenticated), the
  research encoders (B-CNAV1 22 100 fields, 160 real MSAS messages, 1600
  NavIC subframes: 0 differences); real recordings, one antenna, truth from
  the broadcast RINEX: ION 2017 RTL-SDR L1 (10 GPS + 5 Galileo ephemerides,
  fix 2.4 m), Pocket SDR 2022 / 2025 (GPS, Galileo, B1C, B1I GEOs, GLONASS,
  NVS-01's L1 = its L5 orbit within 0.4 m; fixes 2.6-5.3 m), NavIC L5 Zenodo
  2019 (a NavIC-only fix in Goa), CTTC 2013, Galmon OSNMA pages (July 2025:
  306 756 tags, none failed; December 2023: 111 245, none failed, once the
  log's own defect is undone - page 15 filed as page 8 (word type 16, sent in
  both, names no time), the 11 "failures" at MACK tag position 5; an
  independent ICD verifier and OSNMAlib agree; tag failures weigh 3 again,
  Don't-use MACKs a note, "OSNMA absent" needs keys arriving or fields
  withheld / 5 sub-frames without it - no finding on either set; the last
  page's field withheld on every satellite of the July pages: the sign from +6
  min to the end), GATEMAN chirp (no false finding at +10 dB); the detection
  matrix (README *After the detection verification*: every system's spoofer
  flagged - one direction at 5 s where the array sees it; B1C at `cpu` Normal
  by the audit at 61 s (High 29 s), Galileo at Low 54 s; every band's CW /
  noise at onset + 1 s; clean 10-min loops: none; a pulsed jammer with
  anti-jam off and a 57 dB-Hz GPS satellite's cross-correlation as QZSS:
  no false finding now); the GPS regression with the other systems off =
  `reg_base_final` but for the satellites above the zenith limit no longer
  published (7 / 12 identical); CPU every system at `cpu` Normal ~12 % of a
  desktop core for 5 antennas (the audit +1 point, a cold start's first
  minutes +2 - Low 8.5 -> 10.7 %; GPS alone 7.5 %, High 14-17 %; a Pi 5 core
  ~3-4x slower)
- End to end (2026-10-23 / 24, `.tmp\ktest\t_gnss.py` of the job scratch): a TEST
  kraken_doa (ports 4707x-4709x, no heimdall, its own folder / settings,
  `KRAKEN_PLUGIN_DIR` = the worktree's plugins, below-normal priority beside
  the live stack, station Auckland) generated (`PLAYBACK_GEN`) and played every
  one of the 21 entries over its WebSocket, each expect row checked every
  second as the page's Check does: the first pass 116 / 120 - fixed: the B1I
  entries start at TOW 180010 (their only D1 subframe 1 came 2 s in, before
  the decoder - started ~1.2 s into a playback - or a channel found again
  after a seam had frame sync: no MEO ephemeris, no fix; reproduced fed live
  with `--serve` from 1.3 s in), the GLONASS CW talker is `CW on GLONASS
  k=-1`, the QZSS spoofer's `Spoofer` row (2 QZSS satellites tracked in the
  loop: no one-direction group) became the `In-band signal` + "QZSS left out"
  rows, and the monitor's "⚠ JAMMING" event (missing in 1 run of 2); the
  final build 121 / 121. Again 2026-10-24 after the zenith rule / audit /
  cross-correlation / jammer / OSNMA commits (264e007..19ce8cf), every one of
  the 22 entries generated fresh, the harness now keeping the DF list as the
  page's `rdfOnStatus` does (a full push replaces it - before, a talker
  kraken_doa had forgotten still passed; the 2026-10-23 run re-checked so:
  121 / 121): 124 / 125 - `gnss-qzss-spoofer`'s "J02 @ 300" failed from ~30
  s (no array fit with four genuine satellites: the zenith rule's 70 deg
  default held the spoofed J02, placed at exactly 70 deg, once its ephemeris
  came - intended; the entry has J02 at 60 now), and `gnss-gal-osnma-forgery`
  passed but with its OSNMA verdict at 192 s in one run, 8 s before its 200 s
  seam (now 260 s: 132 / 162 s); then 125 / 125, bearings within 0.6 deg on
  the clean skies (the chirp's G29 3.2, the spoofer's faked G05 4.3), OSNMA
  authenticated at 161 s, the open sky's G14 (75 deg) and the QZSS sky's J02
  (70 deg) never a talker, doa_settings.json byte-identical after every Stop,
  0 samples dropped (the test exe renamed `kraken_e2e_test.exe`: another
  session's `krakensdr.exe` start-up sweep stops every `kraken_doa.exe` of
  the user). UI (`.tmp\ktest\t_ui_gnss.py`: headless Chrome over
  the DevTools protocol on the test build's page, two live playbacks + the
  captured rdf / map messages of all 21 entries): every kind, the list's
  order / heads / name cells, the glyphs and hidden second-signal points; Δ
  pos within 0.6 deg on every system's clean scene below 65 deg elevation,
  20-170 deg on the spoofers' faked satellites; 0 page errors
- Limits (README *Limits*): a satellite inside the array's beam around a
  strong SWEPT jammer reads a few degrees towards it; no azimuth near the
  zenith (held back - before the ephemeris / almanac gives its direction a
  satellite is judged by its in-phase signature only: a larger array's
  satellites between its limit and ~70 deg get a bearing then; without the
  array fit the 70 deg rule); at `cpu` Normal a rich L1 sky gives B1C no slot (not in the fix; a
  B1C spoofer seen by the audit later - 61 s against High's 29 s, at Low 97 s
  - and only with an array; PRNs it hasn't found yet wait for its next blind
  sweep, ~6 min at Normal; a spoofer at the genuine signals' own power isn't
  seen by the audit: one copy per PRN, no second-signal search); OSNMA's
  "absent" sign doesn't see a spoofer that breaks the withheld page's CRC
  instead of zeroing its field (= page loss); GLONASS: 4 of 15 channels per
  tuning (rarely a fix), pull-in under ~32 dB-Hz unreliable; NavIC L1 not
  verified on air (whether NVS-01 sends it is unknown); OSNMA can't tell a
  spoofer that never sends it from a sky without it, a replay under 165 s
  stays authenticated by the slow MAC, with `osnma_cold_start` none is caught;
  the playback loops (OSNMA authenticates in the first pass only); not
  tried on the live array
  (needs active GNSS antennas on the bias tees)
