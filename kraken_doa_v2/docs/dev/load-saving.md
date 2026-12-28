# Load saving

When the computer can't keep up, kraken_doa slows down what nobody loses data
by, so that heimdall's sample threads get the CPU time and the memory they
need. heimdall itself raises its conversion threads for a moment when sets
pile up. Added 2026-12-25; the user: "automatically reduces load on
non-critical code paths if the CPU is struggling ... to avoid sample drops and
loss of coherence".

## heimdall: the fast part

- The USB readers and the sample drain always had realtime priority; the
  conversion (L2-raw -> 8091) runs at normal priority and competes with every
  other program. Its queue holds 16 sets, ~107 ms: nothing outside heimdall
  can react in that time.
- `CatchUp` (sdr_pipeline.cpp): 5 sets waiting (2 while calibrating, where the
  queue holds 4) raise the conversion threads to SCHED_RR 5 until the queue is
  empty, at most 200 ms, then 40 ms at normal priority (config.h
  `CONVERT_BOOST_*`). Needs the same rtprio permission as the readers; without
  it nothing changes. `HEIMDALL_CONVERT_BOOST=0` turns it off (tests).
- Header flag `0x8000` (`pipeline_behind`, config.h `BEHIND_*`): 6 sets waiting
  in L2-raw, 10 packets in a dongle's L1, a set dropped, or this client
  skipped; held 0.5 s. It comes before sets are lost.
- Status field `conversion_boosts`.

Measured on an i7-11800H, heimdall (rig, 5 dongles) on one core with 24 busy
loops: 569 - 984 sets lost in 12 - 20 s without the boost, 0 with it (6 pairs
of runs, both orders), the same CPU time.

## kraken_doa: the slow part

`load_rules.hpp` holds the rules (no clock, no thread;
`tools/load_rules_test.cpp`), `load_guard.cpp` measures every 250 ms:

| Input | Effect |
|---|---|
| samples wait: heimdall's flag, or 30 packets (~200 ms) in our own receive queue | one level up at once, another every second it lasts, to 3 |
| ... on a computer with CPU < 70 % and enough memory | only when it lasts three steps (one late moment is no trouble) |
| CPU >= 92 % for 3 s (Linux: without niced processes, so without the decoders) | level 1, never more: samples that come in time need no help |
| available memory below 10 % of the total, 160 - 300 MB (a small computer: 25 %) | level 1; below 60 % of that: level 2; unused heap back to the system, once a minute |
| 10 s without any of it | one level down; a relapse within 30 s doubles the wait, to 2 min |

Memory counts because of a night on a Pi 4 (2026-12-25): of 5210 lost
sets ~3000 fell in the 31 of 228 minutes with less than 150 MB available, while
both apps together used 130 - 180 % of the four cores' 400 %.

| Slowed down (`loadguard::pick`) | 0 | 1 | 2 | 3 |
|---|---|---|---|---|
| frames to the pages (spectrum, waterfall, sweep), a second | 20 | 10 | 5 | 3 |
| bearing spectrum, share of a core | 25 % | 12 % | 5 % | paused |
| Signal ID, time between looks | x1 | x2 | x4 | x4 (and no early first looks) |
| heat maps, at most every | 2 s | 5 s | 10 s | 20 s |
| Voice to Text | all | no live text | no live text | finished transmissions wait |
| Educational graphs, time between blocks | x1 | x2 | x4 | x10 |

A plugin that can't keep up: what waits for its pipe (at most 1 s, 67 MB at
2.4 MHz with five antennas) sits in 256 KB chunks that are given back as they
are written (`utils/chunk_queue.hpp`, 2026-12-25). One string held the written
part as well and doubled its capacity: a 281 MB block on a Pi 5. A plugin
reading at 60 % of the rate: 131 -> 69 MB at the most (i7-11800H), the same
blocks delivered.

Never touched: decimation, DoA, audio, squelch, the scanners' spectrum, the
decoders, recordings. The decoders already run niced, and a nice level can't be
lowered again without privileges, so it is not a level's tool.

With all of that on and two clients: 18 % of a core at level 0, 16 / 14.5 at
1 / 2, 11 - 12 at 3 before level 3 paused the bearing spectrum (i7-11800H).

- `LOAD_SAVE:0|1` (sidebar *Load saving*, saved, off by default - the user,
  2026-12-25: on a Pi 4 / 5 it showed no measurable gain, what helped was
  heimdall's catch-up priority, which stays on);
  `system_status.load` = `{"on","level","why"}`, why = `behind` / `cpu` /
  `memory`; the page's host line says "Saving load". One stderr line a minute at
  most when it goes up.
- Off during a debug playback (it runs as fast as the computer can).
- `KRAKEN_DOA_LOAD_LEVEL=0..3` (tests) fixes the level; `tests/run.py` sets 0.
- An older heimdall never sets the flag: the other inputs still work.

Tests: `tests/suites/load-saving` (starved core; heimdall behind -> level 3 ->
switch -> recovery), `unit` (rules), `page` (`saving`). Not tested: the effect on
a real Pi beyond that comparison; the memory rule beyond its rules.
