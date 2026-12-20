# Directions: the router and the guidance (navigation part B)

Part B of offline navigation: a route over a road file (part A1) and the
guidance that follows the station along it. The contract is
`navigation.md` sections 8, 9 and 11 (rules R1 - R14, G1 - G22); section 10
says what the page does with the messages. This file is the design as
built, the measurements and the tests. Built 2026-12-20 on branch `nav-b`.

| File | What |
|---|---|
| `src/nav_router.cpp`, `include/nav_router.hpp` | the router: snaps, the search, the line, the steps. Pure: no thread, no globals |
| `src/nav_guide.cpp`, `include/nav_guide.hpp` | the guidance engine: the tick thread, the route worker, the commands, the messages |
| `src/rdf_mapper.cpp`, `include/rdf_mapper.hpp` | `rdfmap::estimate(vfo, &lat, &lon)`: the one read of the DF mapper (section 5) |
| `src/control_handler.cpp` | the `NAV_` hook, `NAV_` in `is_query_command`, `nav::sync_messages()` in the connect sync |
| `src/main.cpp` | the region source, the release hook, `nav::start()` after `roads::start()`, `nav::stop()` before `roads::stop()` |
| `include/config.hpp` | the `NAV_` constants (section 11 of the contract) |

## 1. The search

**States** are (directed edge, phase). The phase carries rule R5's
restricted roads: 0 = the restricted stretch leaving the start, 1 = open
roads, 2 = the restricted stretch reaching the destination; a restricted
edge after an open one is phase 2, an open edge after phase 2 is not
allowed. A state's cost is the time from the start point to the end of its
edge (forward) or from its start to the destination point (backward).

**Bidirectional A\*** with average potentials: pf(v) = (pi_t(v) - pi_s(v)) / 2,
pi the great-circle distance to the destination / from the start times
0.995 at 100 km/h (no road is faster, every penalty is >= 0, so both are
lower bounds and pf is consistent). The two sides take turns by the
smaller top key; a state is pruned at its pop when g + pi to the other end
is not under the best meeting mu; a meeting is checked on every
relaxation in both directions (forward reaching an edge the backward side
has, and the other way); the search stops when topF + topB >= mu or a heap
is empty. The start and destination on the same piece in the right order
are a direct route (one edge, cut at both ends) that the search can beat.

**Memory**: per side a label array (16 B: g, the edge, the parent with the
phase and a done bit), an open-addressed hash table edge*3+phase -> label
(8 B slots, murmur3's finaliser as the hash - a multiplicative hash gave a
3 s outlier on NZ), and a binary heap of (key, label): about 70 B per label
in all, measured (peak RSS less the mapped file over the labels of the
largest search). `NAV_SEARCH_MAX_NODES` (3 000 000) caps the labels of both
sides: ~210 MB at the cap; New Zealand's longest route (Cape Reinga to
Bluff, 1.66 M labels) fits. The edges' directions at their ends (15 m in)
are kept in a direct-mapped cache of 2 x 32768 entries (768 KiB). Nothing is
written to disk, nothing is prepared ahead (rule R6).

**Cancel / caps**: the cancel flag and the clock are looked at every 256
pops (cancel seen within 1.3 ms, section 7); the label cap and
`NAV_ROUTE_MAX_S` end in `TOO_LONG` (rule R6's sentence). The time is one
budget from the start of `route_snapped()` for both searches (the strict one
and the relaxed one below): the second starts with what the first left and
returns `TOO_LONG` at once when nothing is left (until nav-b2 each had the
whole 20 s).

**The relaxed second search**: when the strict search finds no path, a
second one allows restricted roads anywhere at 10 times their time. It
finds the way out of a pocket of open roads that only restricted roads
lead out of (a gated estate: the start's or destination's own stretch is
open, the restricted one is beyond it). Only when both find nothing is it
`NO_PATH` ("No route by road"). Of 500 random NZ pairs 12 are `NO_PATH`
(islands without a car ferry in the data, private networks).

**Numbers that are not usable** (nav-b2): angles are wrapped in closed form
(`std::remainder`, no loop - a heading of 1e300 or infinity used to hang
the search in `wrap180`); a heading that is not finite is no heading
(`moving()` in the snap and in the search); a start position that is not
finite or lies outside +-90 / +-180 is `NO_START`, such a destination
`NO_DEST` (in `snap_start()`, `snap_dest()` and `route_snapped()` itself).

## 2. Costs (rule R4)

| Class | km/h | | Class | km/h |
|---|---|---|---|---|
| motorway | 100 | | residential | 30 |
| trunk | 90 | | living_street | 10 |
| primary | 65 | | service | 15 |
| secondary | 55 | | road (unknown) | 30 |
| tertiary | 45 | | track | 15 |
| unclassified | 40 | | ferry | 25 |

- A link (`*_link`): 60 % of its class's speed, at least 30.
- The speed is the smaller of that and `maxspeed` (mph converted by the
  importer), at least 5 km/h.
- An unpaved road: its time x 2. A ferry: x 1.2. A toll: nothing.
- **Turns**, by the change of direction (the shapes 15 m either side of the
  node, planar): under 20 degrees 0; under 50 2 s; under 135 10 s across
  the oncoming side, 5 s with it; up to 175 14 s / 8 s; over 175 90 s.
  Across = a left turn where traffic keeps right (the file's `left_hand`
  flag, from the roundabouts' winding). A turn costs only where there is a
  choice: two or more ways on (the way back not counted). A bend in the
  road with no other way on costs nothing.
- **U-turn** (back onto the same piece): 90 s, and only at a crossing or a
  dead end - not where the road just goes on (a node with one way on).
- **Nodes passed**: traffic signals 8 s, stop 5 s, give way 3 s,
  mini-roundabout 4 s. A barrier (rule I14) is never passed; a gate is.
- **The start's direction (R3)**: with a heading and over 2 m/s, the
  piece's direction at the road position (measured from 10 m before to
  10 m after it along the piece - a shape vertex's own segment gave a
  wrong side) within 60 degrees of the heading starts free and the other
  costs the 90 s U-turn - when exactly one direction matches. A heading
  across the road (neither within 60): both free.

## 3. Snaps (rules R1, R2)

- **Start**: the file's 32 nearest road positions within 5 km (8 until
  nav-b2: a tunnel's bores and ramps could fill them). The first that is
  not on an *island* (an undirected flood from the piece reaching fewer
  than 64 nodes: a driveway behind a bollard, a car park's aisles) -
  islands are passed over only when a road that is not one lies within
  300 m more than the nearest (a village's own small net far from any
  other stays the end, and the search says "No route by road"). With 32
  candidates that rule sees further: 8 of 3 000 scan routes (section 4.1)
  that were `NO_PATH` from an island start now start on the road 280 m
  away. With a heading, a candidate within 15 m of that one whose piece has
  an edge within 60 degrees of the heading is taken instead (the right
  side of a dual carriageway).
- **Tunnels** (both ends, nav-b2): a road in a tunnel is taken only when no
  road in the open (that the end would take: not an island; for the
  destination of the same kind, minor or major) lies within 20 m more than
  it. The heading never picks a tunnel's road when the end is in the open:
  a start moving the way only the tunnel below goes stays on the road above
  (with the start's U-turn cost if that road runs the other way) - a fix
  does not come from inside a tunnel. A road in a tunnel that is the only
  one within 20 m more is the end (a fix in a long tunnel from dead
  reckoning). Bridges: nothing special.
- **Destination**: the 64 nearest within 25 km, islands as for the start;
  the first that is not a motorway, trunk road, their link or a ferry, else
  the nearest of those. The file's nearest-query takes no class filter: when
  all 64 nearest positions are on motorway pieces the nearest is taken
  even if a minor road is a little further.
- **Which region**: every ready file is tried; the one where both ends snap
  with the smallest sum of the two distances (R1).
- A position that is not finite or outside +-90 / +-180: no snap (section 1).
- `end_gap_m` is the geodesic distance from the road position to the
  destination (the file's nearest-query measures planar: they differ by
  up to ~0.2 % at 10 km).

## 4. The line and the steps (rules R8 - R10)

The line is the edges' shapes, the first and last cut at the road
positions (the nearest point of the shape); `cum_m` by Vincenty per
segment; `cum_s` the edges' times scaled so the last equals the route's
cost (penalties spread in proportion).

Steps, per node of the route; the angle is the line's change of direction
there, measured 15 m either side along the line (not each edge's own
15 m: a jog of 3 m or an S-bend shorter than 15 m is not a turn).

- **depart**: the first, compass direction of the line's first 15 m. A
  start against the heading (the U-turn of R3) says only the direction to
  take ("Head east"): there is no separate U-turn step (see section 9).
- **roundabout at the start**: a route that begins on a ring and leaves it
  has its `roundabout` step right after `depart`, at the same point (`at`
  0, the depart's `dist_m` 0), exits counted from the start's piece on; a
  route that begins on a ring and ends on it has none.
- **ferry**: onto a ferry. **turn uturn**: back onto the same piece.
- **roundabout**: entering a ring; at the end of each ring edge passed every
  road that leaves the ring there counts (a restricted one too; one that
  only enters has no edge out of the ring and does not), the node where the
  route leaves counts 1; the name / ref are the exit road's. A route that
  ends on the ring has no step for it (it used to say "exit 0").
- **exit**: motorway / trunk -> its link, by a change of direction under 50
  degrees; `mod` from the comparison with the straightest other way;
  `exit_ref` from the junction node (I14). **merge**: link -> motorway /
  trunk, under 50 degrees, `mod` by the angle (driving side when
  straight). A sharper one is a `turn` by its angle (no `exit_ref`; a
  merge's `dest` dropped).
- **turn**, 50 degrees or more, wherever another road piece meets the node
  - any piece: a one-way against, a restricted road, a turn a restriction
  forbids (contract R9 since a6510add); before nav-b2 only where another way
  on was open, so a turn at lights whose other arms are one-way came out
  without a step, and a name change at a 92 degree corner as `continue`.
- At other nodes (under 50 degrees, or 50 or more with no other piece), by
  the other ways on (not back, not restricted):
  - none: no step (the road bends; also with a new name) - except a bend of
    50 degrees or more just after a turn of the same side that rule R10
    makes one with it (below): that turn's second half;
  - **keep**: the taken way and the straightest other within 35 degrees
    (a fork) - unless the taken way is the same road, the straightest and
    under 20 while the other is another road (the road goes on: nothing),
    or the other is the same road going on under 20 while the taken one is
    another road at 20 or more (a slight turn off the road);
  - straight (under 20) and the straightest: nothing on the same road,
    **continue** onto another;
  - the same road, the straightest, under 50 with every other way at least
    40 more: nothing (the road bends at a side road);
  - else **turn** by its angle band (20 / 50 / 135 / 175).
- **continue** for a new name under 50 degrees: only where the name
  changes, and not for a name that ends (no name after), not for the same
  `ref` going on, not for a bridge or tunnel of its own name shorter than
  1000 m, not for a name the route keeps for less than 300 m (to the next
  change of name or the end, along the line), and not for a name the driver
  was last told (the name of the last step) - so a road that changes name
  for a short stretch not said and back again says nothing.
- **arrive**: the last point; `left` / `right` when `end_gap_m` > 10 m (the
  side of the destination against the line's last direction).
- **R10 / R9's median rule**: two turns of one side are one when within
  25 m of road, or within 30 m when together they turn the route round by
  150 degrees or more (across a median); an exit or a merge joins a turn or
  each other only by the second (median) rule. A run of such turns joins
  into the first one's place while each stays within 25 / 30 m of it. The
  joined turn's angle is the line's change of direction from 15 m before
  the first to 15 m after the last (over 175: `uturn`): not the sum of
  their angles, which counts the stretch between them twice when they are a
  few metres apart (a 90 degree corner drawn through four nodes 4 m apart
  summed to 245 degrees, a "U-turn"). Any two turns under 1 m apart are
  one. Two steps under 5 m apart that are not both turns are one, the
  second at the first's place; a turn then a new name 0-5 m on is the turn
  onto that name (it used to become a `continue` and lose the turn).
  Depart and arrive are kept.
- Each step carries `why` (the rule that made it) for the tests; it is not
  sent.

### 4.1 The fix round (nav-b2, 2026-12-20)

After review 3 the steps, the ends, the loops and the time budget changed
as above. What each change did, on New Zealand's file (`nz64_new.kroads`,
made by this tree's importer). Scratch `/home/carl/.claude/jobs/2572c977/tmp/nav/b2/`:
tools in `t/`, outputs in `final/` (first line of each: the commit).

Scans: 400 random pairs in Auckland, 1 500 in Wellington, 1 500 in
Christchurch (`t/scan2.cpp`; seeds 20261201 - 03), before = the router of
a6510add, after = 60f0c33a. "Unsaid" = a node where the route's own edges
turn 60 degrees or more and no step lies within 31 m; "line" = of those,
the ones where the line itself turns 50 or more (15 m either side).

| Check | Auckland before -> after | Wellington | Christchurch |
|---|---|---|---|
| unsaid turns (of them public roads) | 91 (15) -> 6 (4) | 284 (21) -> 10 (6) | 248 (19) -> 9 (7) |
| of them the line turning 50 or more | 85 -> 0 | 277 -> 0 | 244 -> 0 |
| `merge` / `exit` at 50 or more | 0 / 0 -> 0 / 0 | 49 / 62 -> 0 / 0 | 39 / 0 -> 0 / 0 |
| `continue` at 50 or more | 95 -> 0 | 263 -> 0 | 494 -> 0 |
| `continue` for a name kept under 300 m | 208 -> 0 | 1443 -> 0 | 908 -> 0 |
| a start on a ring: no or a wrong step | 2 -> 0 | 22 -> 0 | 5 -> 0 |
| `roundabout` exit 0 or over 6 | 1 -> 0 | 20 -> 143 (below) | 1 -> 0 |
| steps per route, routes found by both | 15.81 -> 15.70 | 19.10 -> 18.49 | 14.20 -> 13.92 |
| routes found | 399 -> 399 | 1480 -> 1484 | 1490 -> 1494 |

The unsaid ones left are jogs: the line turns under 50 degrees (3 - 45)
because the two edges' turns cancel within 15 m (an offset crossing, a
road's two carriageways meeting). Wellington's exits over 6 are the Basin
Reserve (a ring of 21 nodes with 3 restricted arms: exits 8 - 11, 142
routes) and one other large ring (exit 8); before, the restricted arms were
not counted. The 8 routes found only after were `NO_PATH` before: they start
50 - 282 m from the road they now take (for the 282 m one: before, all 8
candidates lay on an island; the 32 reach the open road). Of the routes
found by both, 459 gained steps, 1 351 lost some (continues for short
names, a route's end on a ring, R10 joins), 1 559 kept their count. The
most gained (+4, +5): service roads and tracks whose corners meet other
pieces (a car park's aisles, a walkway's side tracks: each corner now a
turn), and turns that were `continue` or `exit`. Two rights 17 m apart
in a car park onto the road back are one `uturn` (R10's 25 m).

Roundabouts against a count of my own (`t/rbtchk.cpp`, independent of the
step code: the ring's edges and their ends' out-edges read from the file):
every ring node in NZ with a restricted or one-way-in arm (5 270), routes
entering before it and leaving after it, starting on it, ending on it.
Before: 274 of 4 607 entered counted differently, every start (4 607) had
no or a wrong step, every end (4 392) said `exit 0`. After: 4 607 / 4 607,
4 607 / 4 607 and 4 392 / 4 392 agree; of the 450 nodes with a restricted
way out, 151 were reachable for the comparison and all 151 agree.

Other tests (outputs in `final/`):

| Test | Before | After |
|---|---|---|
| synthetic maps (`t/syn.py`, 120 checks: 49 new on two new maps M8, M9) | 96 / 120 (the 24 fails: the new rules) | 120 / 120 |
| R12 against `t/ref.cpp`, 500 NZ pairs (261 with a heading); R11 twice | 500 / 500, R11 500 / 500 | 500 / 500, R11 500 / 500 |
| the search unchanged: the same 500 pairs before and after | | 498 with the same road positions, all 498 with the same result and cost; 2 start on another piece (the 32 candidates): `NO_PATH` -> a route |
| heading, start / destination lat / lon of 1e300, -1e300, NaN, +-inf, 91, -181 (`t/badin.cpp`, 45 runs) | 8 hang (heading +-1e300 / +-inf in `wrap180`; a destination longitude of +-1e300 / +-inf), a bad destination latitude `OK` with `end_gap` NaN | every run returns within 16 ms; a bad position `NO_START` / `NO_DEST`, a bad heading no heading |
| one time budget: a search slowed by 20 ms every 256 pops, `max_s` 8, a pair whose strict search fails at 7.05 s | the relaxed search finds the route at 9.91 s | `TOO_LONG` at 8.01 s |
| mutants, one per new check (`t/mut.sh`) | | 19 / 19 caught |
| g++ 11 `-Wall -Wextra` on `nav_router.cpp` | 0 warnings | 0 warnings; clang 14 `-Wall -Wextra`: 0 of its own |

## 5. The guidance engine (rules G1 - G23)

**Threads**: a tick thread (every `NAV_TICK_MS`) and a route worker. The
uWS loop only hands commands over (`nav::handle_command`, a few
microseconds under the engine's lock). Messages go out with
`WebSocketServer::broadcast_json_message` (thread-safe: it defers to the
loop), never with a lock of nav held.

**Locks**: `g_mu` (the engine's state) and `g_map_mu` (the open road
files, their use counts, the running search's cancel flag, the released
regions). `g_map_mu` may be taken under `g_mu`, never the other way round.
Neither is held while nav calls out: `station_info.resolve()`,
`rdfmap::estimate()`, the region source (`roads::ready()`), a broadcast.
The DF mapper takes only its own lock in `estimate()` and never calls nav;
the store never holds its lock while calling the release hook and nav
never calls `roads::ready()` from inside the hook.

**The route worker** takes one job at a time (the newest; a new one
cancels the running search through its flag - rule G13). It lists the
regions, opens (or keeps open) their files and counts them in use, snaps
and searches with no lock held, makes the `nav_route` message (thinning)
with no lock held, then installs the route under `g_mu` if the job is
still the latest of the same navigation (else the result is dropped). A
search cancelled by a release and not replaced is queued again.

**Release (G18)**: `nav::release_region(id)` (called by the store before it
deletes or replaces `<id>.kroads`): under `g_map_mu` it blocks the id at
the generation open (or last listed), cancels the running search if it
uses the file, waits for the use count to fall to 0 (bounded at 3 s; a
cancelled search lets go within milliseconds - 200 releases: slowest
8.3 ms) and drops nav's hold of the file; then it notes the id for the
tick. The open files are shared: the route worker holds each file it
searches (`std::shared_ptr`) and lets go of it under `g_map_mu` before it
counts the use down, so a release woken by the count closes the mapping
itself before it returns. A search that does not let go within the 3 s (a
stalled SD card) keeps its hold: the hook returns all the same, the search
reads on from its own mapping (on Linux the store's unlink / rename leaves
it valid; on Windows the store's replace then fails) and the mapping closes
when the search ends. The worker does not open a blocked id again until the
listing shows another generation (the new file) or no longer has it -
between the hook and the store's rename the listing still names the old
file. The tick then ends the route ("failed": "The road data was removed")
when the id is gone, or routes again (job REGION) when its generation
changed. **A replace that failed**: the store calls
`nav::restore_region(id)`; the block goes, the route in use stays (the
tick stops looking for a new file), and a navigation that failed meanwhile
looks again at its next 15 s.

**States and timers**:

| State | When |
|---|---|
| `routing` | a navigation without a route yet (the first search runs or waits for a position) |
| `guiding` | a route in use, the station on it |
| `off_route` | more than `NAV_OFF_M` from the line at 3 new fixes running (each fresh - under 3 s - and over 1 m/s); a route that began away (below): more than its start gap + `NAV_APPROACH_M` until the station has been on it; a new route is asked at most every `NAV_REROUTE_MIN_S` (while new routes keep beginning away: 5, 10, 20, 40, 60 s); back on the line before one comes: `guiding` |
| `arrived` | placed, and within 30 m of road of the end (or past it); a point destination ends 20 s later (`on:false`); a followed estimate stays on |
| `no_position` | no usable position for 5 s: lat and lon 0, or the fix's time unchanged for 5 s (the age of a fix is measured from when its time last changed here, not against the clock - a Pi without network time can be hours off the GPS's) |
| `failed` | no route: `why` = R1 / R6 / R7's sentence or "The road data was removed"; the route kept if there was one (an off-route search that fails keeps the old route and tries again after 15 s); with no route, looked at every 15 s: tried again when the road data changed (a region ready, replaced, back - so a navigation started before its region was ready recovers by itself) or, unless the data was removed, when the station has moved 100 m or the destination is a followed estimate |

- **The station's values (G2)**: read once per tick (and at `NAV_GO`, and
  by the worker when a route comes) and bounded there, for every source
  alike (gpsd, the Phone, a recording's track, a fixed station): a
  latitude / longitude not finite or outside +-90 / +-180 is no position; a
  heading not finite is none, any other is taken modulo 360 (`std::fmod`);
  a speed negative or not finite is unknown (0: no off-route count, no
  heading measured). A followed estimate outside those bounds is no
  estimate (`to.stale`; `NAV_GO` to it is refused "No transmitter estimate
  yet"). Every angle wrap in the guidance is closed form (`std::remainder`,
  an integer `%`): no value makes a loop run. The router gets only bounded
  values from here, whatever its own checks.
- **Progress (G9)**: the nearest point of the line in a window from 30 m
  behind the last position to 100 m + the speed (at least 15 m/s) x 1.5 x
  the time since the last fix ahead (a gap widens it); a segment driven
  the other way (heading over 90 degrees off) counts 25 m further. The
  heading for that: the fix's own above 2 m/s; under 2 m/s the last one
  measured above it, for at most `NAV_HDG_KEEP_S` (120 s) - one jittery fix
  of a vehicle creeping toward a median U-turn does not put it on the way
  back. The position moves forward only.
- **A new route is taken up where the vehicle is (G10)**: until the station
  has been within `NAV_OFF_M` of a new route's line ("placed"), the window
  runs from the route's start to 100 m + the speed (at least 15 m/s) x 1.5
  x the time since its search was asked - however long the search took
  (the worker places the station once when it installs the route, the
  tick from then on). Placed, the window is the one above.
- **A route that begins away (G10)**: its start gap (`Route::start_gap_m`,
  the start position to its road) over `NAV_OFF_M`. Until placed, the
  station is off it only when more than the gap + `NAV_APPROACH_M` (100 m)
  from the line; nothing but `start` is said before it is placed. The wait
  before the next off-route search: 5 s, doubled for each new route that
  again begins away while the one before it (also away) was never placed,
  up to `NAV_REROUTE_MAX_S` (60 s); 5 s again once placed. (The search
  times are from when each was asked.)
- **Followed estimate (G12)**: `rdfmap::estimate()` each tick (the tick
  thread, no lock); `to` follows it; a new route when it has moved more
  than max(100 m, a tenth of the straight distance to it) since the route
  was made and `NAV_EST_MIN_S` since the last; gone: `stale`, the last kept.
- **Say (G14 - G16)**: `start` at the first route (that tick's `next` is the
  depart step itself and `then` the first turn when within 400 m - the
  page's start sentence "Head east, then turn left"); for the next step:
  `now` (speed x 4 s, 15 - 80 m), `near` (x 12 s, 80 - 400), `far` (x 35 s,
  300 - 2000), each only when the stretch from the step before is at
  least that distance, each once, at most one per tick, the arrive step
  never `now`; `arrive` when G11 holds. The first step ahead on a new route
  that is not the navigation's first (off the route, a moved estimate,
  replaced road data) has no stretch rule: a turn 35 m after a re-route is
  said `now` at once. Nothing but `back` is said while the station goes the
  wrong way (from the first tick of it). `say` is null in a new navigation
  until its first; `n` keeps growing across navigations (a page's mark).
- **Going the wrong way (G23)**: while `guiding` and placed, a new fix
  (fresh, and a time stamp not seen before - off-route's notion; one with
  no stamp counts at every tick) with its own heading (over 2 m/s; a kept
  heading never counts) within `NAV_OFF_M` of the line, more than
  `NAV_BACK_DEG` (120) from the direction of the segment the station is
  projected on - that segment's own, not the line after its end node (at
  a U-turn's node the next one is the way back). At 2 new fixes running
  (`BACK_FIXES`): `"back": true` in `nav` (the key absent otherwise),
  until the first new fix without it, or at once when the state leaves
  `guiding`. A tick without a new fix changes nothing: at 1 Hz one
  reversed course reading is one fix, not two ticks. When it begins, a
  `say` of kind `back` (`i` the next step, `dist_m` 0) unless one was said
  in the last `NAV_BACK_MIN_S` (30 s, across routes and navigations); it
  goes before every other kind and, when the tick's one say went to
  `start`, on the next tick. Nothing else is said at a tick whose fix goes
  the wrong way, nor while `back` builds up.
- **Messages**: `nav` every tick while on, once at the end (`on:false`),
  with `ack` only when the command had a valid `req` (a malformed command
  is refused without an ack - nothing to tie it to); `nav_route` per new
  route and in the connect sync / `GET_NAV`. Numbers: lat / lon 6 (to) or
  7 (pos) decimals, everything else whole. The line: Douglas-Peucker at
  2 m keeping every step's point and every 256th point (plain
  Douglas-Peucker is quadratic on a zig-zag: 200 000 points held the worker
  for minutes); over 1 MiB the tolerance doubles until it fits; `at`
  re-counted; longitude differences across 180 degrees unwrapped.
- **Commands**: `NAV_GO` / `NAV_STOP` only from a page's own socket
  (`from_page && !g_replaying_settings`); the assistant has no raw command
  tool and `NAV_` is a query command (never saved, so never replayed, not
  echoed). `GET_NAV` from anyone. A name: control characters out, trimmed,
  cut to 60 characters (UTF-8 aware).
- **Logs**: "navigation: started / new destination / route 4.3 km, 12
  steps, 9 ms / new route ... (off the route | the estimate moved | road
  data replaced) / no route (<sentence>) / ended (arrived)" and
  "navigation: refused NAV_GO - <why>"; never a position, a name or a
  destination.

**The estimate getter** (`rdfmap::estimate`): under the mapper's lock it
reads the key (VFO, "") - the VFO's own grid, the one the page's
`driveEst()` reads as `rdfGrids[rdfGk(driveVfo(), '')]` - and returns its
`est` when valid (rebuilt with the grid, at most every 2 s). During a
recording's playback the mapper runs in its sandbox (`set_sandbox`), so the
getter returns the playback's estimate - guidance then follows the
recording's station and transmitter (rule G2: the station moves with the
recording too).

### Fix round (branch `nav-b3`, 2026-12-20)

After a review that showed each defect with a script (the probes in the
job's `nav/rev3/`). Constants added: `NAV_HDG_KEEP_S` 120, `NAV_APPROACH_M`
100, `NAV_REROUTE_MAX_S` 60, `NAV_BACK_DEG` 120, `NAV_BACK_MIN_S` 30.
Outside nav's files: `src/roads_store.cpp` calls `nav::restore_region(id)`
when its `fs_replace` after the release hook fails (`child_ended`), with
`#include "nav_guide.hpp"`.

**Tests**, scratch `/home/carl/.claude/jobs/2572c977/tmp/nav/b3/`:
`t/drive3.cpp` (the review's `drive.cpp` grown: `nav_guide.cpp` and the
real router behind stand-ins for the station, the estimate and the
broadcast, driven by scripts of fixes; `follow` drives a route line),
`t/t3.py` (the scenarios and their checks), `t/g3tool.cpp` (the release
hook and the restore), `t/mutants.py`, `t2/rxbounds.py` (the TEST receiver
with the stand-in gpsd and the Phone source). A slow search is a TEST
seam in a copy of `nav_router.cpp` (`t/mkslow.sh`: `SLOW_MS` sleeps at the
start of `route_snapped`, before the search reads the file) - never in the
shipped code. Dev machine (i7-11800H), load 6 - 14, New Zealand's file of
61 MB. Before = the integration tip a6510add; outputs in `before/`,
`runs/`, `final/`.

| What | Before | After |
|---|---|---|
| `uturn.script`: 14 m before a median U-turn at 1 m/s, one fix 5 m toward the way back | `next` "arrive in 722 m" for good | `next` stays the U-turn (0 ticks of arrive); 125 s later (the kept heading expired) the same fix is taken as it comes |
| a first search slowed to 5 / 10 / 19 s, driving the route at 50 / 100 km/h (Auckland centre - airport) | (the review's 9 s on the Waikato: 4 routes in 60 s, 83 of 105 ticks `off_route`) | each: 1 route, 0 ticks `off_route`, taken up 0 m off; every step passed got its say (or was the `start` say's `then`) |
| a followed estimate's new route after a 10 s search at 100 km/h | - | 2 routes, 0 ticks `off_route`, taken up 0 m off |
| `storm.script` (390 m offshore at 8 m/s), 1 min / 10 min | 13 / 121 searches (5.3 MB of `nav_route` in 10 min) | 3 / 3 (gaps 21.6 s) |
| a boat heading out to sea, 10 min | - | 12 searches, gaps 18.9 16.9 20.8 39.7 93.4 then 60 s |
| car park: start 118 m from the road, 60 s about in it, out, 60 s on | - | 1 route, 0 ticks `off_route` |
| a track the map lacks left behind at 5 m/s | (off at 40 m) | `off_route` at 228 m (start gap 118 + 100 + one fix) |
| after routes that began away, onto a route and off it at once | - | the waits 10 s, then 5 s again (not 20) |
| `hang1.script` (heading 1e300 at `NAV_GO`) / `hang2.script` (longitude 1e300 while guiding) | the worker / the tick never return (timeout) | route made, `pos` null, `no_position`; exit at once |
| engine: 1e300 -1e300 NaN inf -inf in lat, lon, heading, speed; GPS, Phone, fixed; routing and guiding (100 runs) | - | 0 hangs; slowest `GET_NAV` 0.15 ms, slowest `nav::stop()` 2.7 ms |
| the receiver: the same values from the stand-in gpsd and the Phone source, routing and guiding (80 cases, 3 `GET_NAV` each) | - | each `GET_NAV` answered in under 2 ms; SIGTERM to exit 0.9 s after them |
| a position out of range (95, 200, 1e300) while guiding | - | `no_position` after 5 s, `pos` null |
| a speed NaN / inf / -5 300 m off the line | - | no `off_route` (speed unknown) |
| a followed estimate NaN / 1e300 / inf / out of range | `to` took it | `to.stale`; `NAV_GO` to it refused |
| `reroute_say.script`: a turn 35 m after a re-route | driven through, nothing said | `now` for it at once |
| a route that begins behind (SH5, R3's U-turn at once) | - | `back` after 0.96 s, one `back` say; turned round: gone after 0.5 s |
| the same, a second wrong-way route 5 s later | - | `back` on it, still one say; never in `off_route` / `no_position` |
| a standing start driven off the wrong way at 10 m/s | - | `back` after 1.0 s, said |
| fast the wrong way, then 1.5 m/s (heading kept) / 2 Hz fixes with two single wrong ones / a route's U-turn driven through, 6 m past its node / `arrived` then turned round | - | `back` 0 ticks in each |
| 60 m past a turn the wrong way (the re-route's turn close behind) | - | only `back` said while going the wrong way; turned round: `near` / `now` for the turn |
| a release during a search stalled 3.8 s, the file deleted or replaced, 200 times (ASan; TSan) | ASan: heap-use-after-free in `route_snapped` at the first | no report under either; each hook returned after its 3 s (slowest 3002 ms) with the search still holding the old file (200 of 200); nothing of an old file mapped once the searches ended |
| the store's replace fails after the hook (`restore_region`) | the region blocked until a restart: "No road data here" | the route stays; a new `NAV_GO` routes at once; a navigation failed meanwhile routes again 15.0 s later |

The first round's suites against the TEST receiver: the wire 42 / 42, the
drives 20 / 20 and 13 / 13, the release hook's 200 (nav-b's `gtool
release`), the smoke. Expected differences: the smoke's re-route now says
`near` for its first turn (113 m, rule G14's new sentence), and the new
route's first `nav` shows the real `off_m` (17 m) where it showed 0 (the
route is taken up where the vehicle is). Mutants: one per new check
(`t/mutants.py`, 20), each caught by its test.

**Not verified**: a recording's track as a source at the receiver (the
same `StationLocation` as GPS, covered at the engine boundary only); the
store's own failed replace (the call is three lines, read, not run - its
`fs_replace` does not fail on Linux without a fault injected); Windows,
where a mapped file cannot be replaced: by reading only.

**Rule G23 by new fixes** (second round, contract 7772381f): `back` counted
2 ticks at first, and at 1 Hz two ticks are one fix, so one reversed GPS
course could raise it and its say. Now it counts new fixes:

| What | Ticks (de107492) | New fixes |
|---|---|---|
| 1 Hz, one reversed fix among 13 good ones | `back` 1 tick, said | never, no say |
| one wrong fix, its stamp repeated for 5 s (2 Hz) | `back` 5 ticks, said | never |
| 1 Hz steadily the wrong way | - | `back` 1.5 s after the first wrong fix |
| 2 Hz steadily the wrong way | - | 0.5 s |
| a route that begins behind / a standing start driven off the wrong way (1 Hz) | 0.96 / 1.0 s | 1.45 / 1.5 s (the tests' bounds 1.5 / 2.0 s are now 2.5 s) |

Mutants: counting ticks again, and one new fix instead of two, each caught.

**A followed estimate end to end** (second round): the TEST receiver built
from `nav-b3`, a copy of the bearings kit's fake heimdall (`b3/e2e/fb_nav.py`:
one WBFM transmitter whose array azimuth follows the moving station, written
once a second from the station's position and heading), the stand-in gpsd,
the real DoA and mobile DF mapper (`RDF:1`), New Zealand's `nz64_g2`; the
station drives Auckland's Southern Motorway at 25 m/s, then each route
navigation gives it at 15 m/s (`b3/e2e/e2e_est.py`, `b3/final2/e2e/`):

| Stage | What came |
|---|---|
| `NAV_GO` est before an estimate | refused "No transmitter estimate yet" (the mapper's first, 6 km wide, estimate came in the same half second) |
| an estimate (r50 540 m, 46 m from the transmitter) after 52 s | route 1; its end 260 m from the transmitter's road point, within r95 (1390 m) |
| the transmitter moved 975 m | new routes as the estimate moved, the gaps 15.0 - 74 s at the page (one 14.9 s: receipt jitter; the receiver asks at ticks 15 s apart); route 8's `to` 479 m from the new place |
| `RDF_RESET:0` | `to.stale` true within 2.1 s; the route kept (route 8, `guiding`) |
| new bearings | `stale` false 4.7 s after the reset |
| the station driven to the end | `arrived` (18 m left); 25 s later still `arrived`, `on` true |

The receiver's log: "navigation: started (a transmitter estimate)", "new
route ... (the estimate moved)" (12 of them), "ended"; no position in
any line.

## 6. Shared files (exact lines)

- `include/config.hpp`: the block "Directions: the router and the guidance"
  (the 8 `NAV_` constants) after the `ROADS_` ones.
- `src/rdf_mapper.cpp`: `bool estimate(int vfo, double* lat, double* lon)`
  after `request_full()`; `include/rdf_mapper.hpp`: its declaration with a
  one-line comment after `void request_full();`.
- `src/control_handler.cpp`: `#include "nav_guide.hpp"`; `NAV_` in
  `is_query_command` after `ROADS_`; the hook after `roads::is_command`;
  `nav::sync_messages()` in `get_connect_sync_messages` after the roads
  state.
- `src/main.cpp`: `#include "nav_guide.hpp"`; after `roads::start()` the
  region source (`roads::ready()` -> `nav::Region`), the release hook and
  `nav::start()`; `nav::stop()` right before `roads::stop()`.
- `Makefile`: `nav_router.cpp`, `nav_guide.cpp` in `APP_SRCS` after
  `roads_file.cpp`.

## 7. Measurements

Dev machine: 11th Gen Intel i7-11800H, 16 threads, 2026-12-20, `-O3
-march=native -ffast-math -fno-finite-math-only`, New Zealand's file of
61 MB (imported with this tree's importer). The machine was shared with
other jobs; the load is said with each figure. Raw outputs in nav-b's
scratch (`out/...`, below), first line the commit.

| What | Figure | Load | Raw |
|---|---|---|---|
| 500 trips of 20 - 40 km by road (pairs 12 - 40 km apart, the first 500 with such a route) | median 42.5 ms, p95 145.5, max 1204 (labels: median 40 k, p95 106 k, max 823 k) | 24 | `out/r13/r13.txt` |
| the same, an earlier run of the same search | median 19 - 21 ms, p95 65 - 80, max 259 - 277 | 6 - 14 | `t/p*.txt` (no commit line) |
| 500 trips 20 - 40 km apart in a straight line | median 52.6 ms, p95 627, max 1376 (harbours, the Waiheke ferry) | 24 | `out/r13/r13.txt` |
| 100 pairs anywhere in NZ: the worst | 3241 ms, 1440 km, 1.67 M labels (median 1046 ms) | 24 | `out/r13/r13.txt` |
| Cape Reinga -> Bluff | 1426 ms, 2092 km, 1.66 M labels, 82 steps | 24 | `out/r6/r6.txt` |
| peak RSS: 1500 trips / 100 country-wide pairs | 110 MB / 185 MB (incl. the touched pages of the 61 MB file) | | `out/r13/trips.time`, `country.time` |
| cancel: the flag to the search's return, 20 searches | worst 1.26 ms | | `out/r6/r6.txt` |
| time cap 50 ms | returned after 50.2 ms | | `out/r6/r6.txt` |
| a release (the hook) while a search runs, 200 | slowest 8.3 ms | | `out/engine/release.txt` |
| `nav::stop()` during a search | 4.4 ms | | `out/engine/release.txt` |
| a 1743 km route of 222 638 points (synthetic) | route + message 202 ms; the line 7 322 B, 871 points (2 m thinning would pass 1 MiB) | | `out/wire/wire.txt`, the receiver's log |
| an Auckland route's line at 2 m | 270 points -> 56 sent, every point within 1.92 m | | `out/wire/wire.txt` |

Per label about 0.75 us on the quiet machine, 1.4 us at load 24 (thread
CPU time grows as much as the wall time: hyper-threads shared, not waiting).
R13's 100 ms at the 95th percentile held on the quieter machine and not at
load 24.

## 8. Tests

Scratch `/home/carl/.claude/jobs/2572c977/tmp/nav/b/`: the tools in `t/`,
the outputs in `out/`. The TEST receiver: the tree copied to `tb/` (`tbt/`
ThreadSanitizer) with ports 28300 - 28307 (`mktb.sh`, `kit/moveports.py`),
run by `stack.sh` as `kraken_doa_nvb` with a stand-in gpsd
(`kit/gpsd_stub.py`) and NZ / Fiji / a synthetic file in its `roads/`.

| # | Test | Result | Output |
|---|---|---|---|
| 1 | R12: router against `t/ref.cpp` (plain Dijkstra over dense arrays, its own cost tables, no heuristic, heap run empty), 500 random NZ pairs (261 with a heading) and 200 Fiji (107) | 500 / 500 and 200 / 200 equal to 0.1 s (NZ 488 OK, 12 NO_PATH; Fiji 86 OK, 114 NO_PATH: islands) | `out/r12/r12.txt` |
| 1 | mutants of `nav_router.cpp`, 60 pairs each: turn sides swapped, signals free, restrictions ignored, restricted roads anywhere, link speed 0.7, unpaved free, slight turn free, heuristic 60 km/h, start U-turn 45 s | all caught (6 - 60 of 60 different); "a U-turn anywhere" 0 of 60, 1 of 500 (a U-turn at the start costs the same 90 s, so one where the road goes on rarely wins) | `out/r12/r12.txt`, `r12b.txt` |
| 2, 3 | synthetic maps (`t/syn.py`, `kit/mkpbf.py` -> the importer -> `t/navtool json`): R3 (heading both ways, slow, across), R4 (each speed, maxspeed / mph, unpaved, toll, signals / stop / give way, turns by side, both driving sides, ferry), R5 (one-way, bollard, gate, no_ / only_ restrictions, restricted road through / at the start / at the end), R7, R2 (motorway beside, end_gap, arrive side), R9 (each turn band, keep, exit + exit_ref + dest, merge, roundabout exits both windings, ferry, continue rules), R10 (a dual carriageway's two turns, two steps 3 m apart) | 71 / 71 | `out/syn/syn.txt` |
| 3 | 200 NZ routes 2 - 60 km: every `at` inside the line, no two steps at one point, ordered, a reason on each, `dist_m` summing to the length, depart first and arrive last; 20 printed in full | 199 OK + 1 NO_PATH, 0 bad | `out/r9/nz_steps.txt` |
| 4 | R1 (two regions; start in each; destination in the other; start at sea), R2 (a destination 10 km off the coast; beyond 25 km), R6 (cancel x20, label cap, time cap), the sentences | 13 / 13 | `out/r6/r6.txt` |
| 5 | R13 timings | section 7 | `out/r13/r13.txt` |
| 6 | the wire against the TEST receiver (`t/wire.py`): every field in routing / guiding / failed / no_position / off, the refusals (with and without a valid req), the name cleaning, the connect sync off and on, GET_NAV, no echo, nothing in the settings, the line decoded against the router's own (2 m), steps' points, a route over 1 MiB | 42 / 42 | `out/wire/wire.txt` |
| 7 | a drive through the stand-in gpsd (`t/drive.py`): real speed with 5 m noise, an excursion, an 8 s gap, 20 s still, a U-turn, arrival and the end 20 s later; 4x with 30 m noise | 20 / 20; 13 / 13 (at 4x two `now` were passed between ticks: `near` was said) | `out/drive/real.txt`, `fast.txt` |
| 8 | a followed estimate at the engine boundary (`t/gtool.cpp`: nav_guide.cpp linked with stand-ins for the position, `rdfmap::estimate` and the broadcast): refusal, follow, 50 / 300 m no new route, 1 km new route, 15 s spacing, stale, back, arrived stays on, GET_NAV x2000 while the tick reads | 15 / 15 | `out/engine/est.txt` |
| 9 | the release hook 200 times (65 deletes, 135 replaces, 67 while a search ran), stop during a search; a failed navigation recovering when a region becomes ready | 6 / 6; 2 / 2 | `out/engine/release.txt`, `recover.txt` |
| 9 | ThreadSanitizer (GCC 11 with `t/tsan_fix.h`: its libtsan lacks `pthread_cond_clockwait`, false double-lock reports without it): the engine tests (est, recover, release x60 on a short route); the receiver (`tbt/`) under tests 6 and 7 (4x) | engine: 0 reports; receiver: 6 reports, none with a nav frame (web_server_main / updater broadcast at start, log stream writes from several threads) | `out/tsan/` |
| 10 | privacy: every file the TEST receiver wrote and its log searched for the destinations, names, route points and command text | 0 hits; the log's navigation lines carry no position or name | `out/privacy/privacy.txt` |

## 9. Not done, not verified, proposed

- A followed estimate end to end (a fake heimdall, DoA, the DF mapper
  building an estimate while the station moves): only at the engine
  boundary (test 8). The getter itself is three lines under the mapper's
  lock.
- A refusal for a caller that is not a page: no outside path reaches it (the
  assistant has no raw command tool; `NAV_` is never saved, so never
  replayed); checked by reading.
- R13 on an idle machine: the last run was at load 24 (p95 145 ms); the
  earlier p95 of 65 - 80 ms was at load 6 - 14.
- The Windows (MinGW) and Linux-glibc (zig) syntax checks: neither is
  installed here. The code uses no POSIX call (threads, chrono,
  `std::filesystem` for the fallback listing only), 64-bit types for times
  and counts. clang 14 + libstdc++ 12: the router compiles; the guidance
  stops on `geo_address.hpp`'s `Json` (an existing header: `std::pair` of an
  incomplete type) - not on its own code.
- A Pi 4 / 5: not measured (the search's speed there, its memory).
- The router's fix round (nav-b2, section 4.1): not on a Pi, not on the
  TEST receiver (the router and its tools only); no MinGW / zig check
  (not installed). A start and its `roundabout` step share the point at
  `at` 0: the guidance and the page must take a first step at the start.
  A ring as large as the Basin Reserve says exit 8 - 11: proposed, a
  ring of more than 6 exits said by the exit road's name only.
- Proposed for the contract: (1) R3 - a start against the heading says
  only "Head <direction>"; a separate "Make a U-turn" step at the start
  would read better (the page would need it as a step at the first point);
  (2) the U-turn and turn costs only where there is a choice (section 2);
  (3) the island rule and the relaxed second search of sections 1 and 3;
  (4) R13's "trips of 20 - 40 km" read as by road; (5) a `failed`
  navigation with no route tries again when the road data changes or the
  station moves 100 m (G5 says only "until NAV_STOP or a new NAV_GO");
  (6) `say` null in a new navigation until its first (n goes on); (7) an
  ack only with a valid `req`.
