# Navigation (turn-by-turn directions, offline)

Directions to a point on the map or to the estimated transmitter, computed
in the receiver from road data kept in the receiver, shown and spoken by
the page - in drive mode above all. Started 2026-12-20. No internet is
needed once the road data is in the receiver.

This file is the **contract** between the parts; change a numbered rule
only together with every part that uses it. Each part's design notes,
measurements and test history are in a file of its own:

| Part | File | Code |
|---|---|---|
| A1 Road file and importer | `nav-road-file.md` | `src/osm_pbf.cpp`, `src/roads_import.cpp`, `src/roads_file.cpp` |
| A2 Road store and the panel's Road data part | `nav-road-store.md` | `src/roads_store.cpp`, the page's OFFLINE MAPS section |
| B Router, guidance | `nav-router.md` | `src/nav_*.cpp` |
| C The page: destination, route, drive mode, voice | `nav-page.md` | the page's NAVIGATION section |
| D Position from the phone | `nav-phone-position.md` | `src/station_info.cpp`, the page |
| E The turned and tilted map in drive mode | `nav-view.md` | the page's DRIVE VIEW section, the map's draw and input code |

Sections 2 - 7 are part A's contract, 8 and 9 part B's, 10 part C's, 12
part D's, 13 part E's.

## 1. Decisions (the user's, 2026-12-18 and -20)

1. Routing is offline, on the receiver. No routing service is called.
2. Road data is compiled **on the platform that runs the receiver** from an
   OpenStreetMap extract (`.osm.pbf`). Nobody hosts compiled files.
3. The compile is a one-off per region; it may take long on a Pi, must not
   need more RAM than the Pi has, and must not disturb reception.
4. Drive mode gets a GPS-like screen: the route, the next turn, spoken
   directions; the phone's own position may be used.

What follows from the rest of the suite:

5. Nothing GPL / AGPL / LGPL, nothing translated from such projects (OSRM
   is BSD, Valhalla MIT, RoutingKit BSD, GraphHopper Apache: readable as
   documentation; OsmAnd, Navit, BRouter's GPL parts, Organic Maps' data
   terms: not used). The PBF reader, the importer and the router are
   written here from the OSM PBF format description and the OSM wiki.
6. The receiver never fetches an extract and the page cannot (the extract
   hosts send no CORS header: download.geofabrik.de checked 2026-12-18 and
   -20): the user downloads the file with the browser and adds it in the
   panel. The rule "the browser fetches, the receiver only stores" holds.
7. The map's roads and street names are the base map's (offline: the saved
   vector map, *offline-maps.md* section 9). The road file holds only what
   routing and instructions need; nothing is drawn from it but the route.
8. A destination is a position: it is never written to `doa_settings.json`,
   a log or a recording, and navigation ends with the receiver.

Not in this version: turn restrictions whose `via` is a way (counted, not
kept: 383 of New Zealand's 5,626 - mostly no-U-turn rules across a
median), a route across two regions (a route lies within one
road file - add a larger region), updating a region in place (add the newer
extract: it replaces the region of the same id), bicycle / foot profiles,
traffic, lane guidance, an assistant tool.

## 2. Road data: words

- An **extract**: an OpenStreetMap file `<something>.osm.pbf` of a country,
  state or region (Geofabrik's download server has them for the world).
- A **region**: one extract compiled into one **road file**
  `roads/<id>.kroads` (cwd-relative, like every runtime file).
- The **importer**: the program that compiles an extract into a road file.
  It is the kraken_doa executable itself, started in another mode (rule
  I1): no extra file to package for Docker, Windows or macOS.
- The **store** (`roads::`, `src/roads_store.cpp`): owns the `roads/`
  folder, takes uploads, runs the importer, tells the pages.

## 3. The importer (rules I1 - I16)

I1. `<kraken_doa> --roads-import <in.osm.pbf> <out file> [--name <text>]
    [--mem-mb <n>] [--tmp <dir>] [--threads <n>] [--stop-with-parent]`.
    `main()` tests
    `argv[1]` for this before anything else of the receiver runs: no
    settings file read or written, no socket, no receiver thread, no
    chdir. (Lines the executable prints before `main()` - a global's
    constructor - can stand before the importer's own: rule I3 has the
    store ignore them.) `--tmp` is made if it is not there. Defaults: `--mem-mb 512`, `--tmp` = the folder of `<out file>`,
    `--threads 1`, `--name` = "". `--stop-with-parent` (the store always
    gives it; a run by hand does not need it): the importer stops as
    told to stop (rule I4, exit 5, nothing left under `--tmp`) within 3 s
    of the end of the process that started it - a receiver that crashed
    or was killed leaves no importer behind. (Windows: the receiver's
    job object ends it at once - no exit 5, and its files under `--tmp`
    stay until the store's sweep at the next start.)
I2. It lowers its own priority at once (CPU: nice 19 on Linux, the idle /
    lowest class elsewhere; I/O: the idle class where the system has one).
    A receiver decoding beside it must not lose samples because of it.
I3. Progress on stdout, one line each, flushed, at most 4 a second:
    `progress <stage> <percent>` with `<stage>` one of `scan` (the ways),
    `nodes` (the positions), `build`, `write`, in this order, and
    `<percent>` 0 - 100 of that stage, never falling within a stage. Any
    other stdout line is ignored by the store. Faults go to stderr.
I4. The end: exit 0 after the one line `done <json>` - `<json>` the
    preamble's values (rule F2) as an object: `{"version":1,"bytes":..,
    "nodes":..,"edges":..,"km":..,"names":..,"restrictions":..,
    "osm_time":..,"bbox":[minlat,minlon,maxlat,maxlon],"left":true}`
    (`bbox` in degrees; the store takes its figures from the preamble, this
    line is for people and tests).
    A failure: one line `error <a sentence for the user>` and exit 2 (not
    a readable OSM extract), 3 (no roads in it), 4 (out of disk space), 5
    (told to stop: SIGTERM / Ctrl-Break), 1 (anything else). The sentence
    is short and names what to do where there is something to do.
I5. `<out file>` is complete and closed when the exit code is 0, and
    absent otherwise (the importer writes `<out file>.tmp` and renames
    it). Everything it made under `--tmp` is gone when it exits, whatever
    the exit; a kill -9 leaves only files named `kroads-*` there.
I6. **Memory**: resident memory stays under `--mem-mb` + 64 MiB whatever
    the extract's size (measured: `/usr/bin/time -v`). What does not fit
    the budget is sorted on disk under `--tmp`. `--mem-mb` below 64 is
    refused (exit 1). Everything that grows with the extract counts: the
    relations and their members too.
I7. **Same answer either way**: for one extract and one `--name`, on one
    machine, the road file is byte for byte the same whatever `--mem-mb`
    and `--threads`, but for the creation time in the preamble (bytes
    24 - 31) and the CRC that covers it (124 - 127). This is the test of
    the on-disk path: compile once with the budget far above the need and
    once with 64, compare.
I8. **The extract is somebody else's file**: every length, count, index
    and offset read from it is checked before use; a blob header over
    64 KiB or a blob over 32 MiB uncompressed (the format's limits) is
    refused. A cut, damaged or hostile file ends in exit 2 - never a
    crash, a hang or an allocation past the budget. Blobs: `raw` and
    `zlib_data` only (zlib is linked already); another compression is
    refused by name ("compressed with lzma: not supported"). Disk is
    bounded as memory is: the importer's files under `--tmp` stay under
    `ROADS_IMPORT_TMP_FACTOR` (16) x the extract's size + 256 MiB; an
    extract that needs more is not a usable one (exit 2, "Not a usable
    OpenStreetMap extract - get it from Geofabrik."), long before a
    drive is full (measured need: New Zealand 1.24 x, Fiji 2.01 x). Sums of the file's delta-coded values never overflow
    a signed integer.
I9. Any order of nodes, ways and relations is accepted (an extract sorted
    the usual way - `Sort.Type_then_ID`, nodes then ways then relations -
    is the fast path). A way naming a node the extract does not hold is
    cut there (extracts are cut at their border). But a region of crumbs
    is never `ready`: an extract whose ways carry their own positions
    (the feature `LocationsOnWays`, required or optional) has no node
    positions for its roads and is refused by name (exit 2, "This
    extract has no separate node positions - use a plain .osm.pbf."); and
    when more of the roads' node references are missing than present the
    extract is not usable (exit 2, "This extract lacks most of its
    roads' positions.").
I10. **What becomes a road** (cars only): ways tagged `highway` =
    motorway, trunk, primary, secondary, tertiary, unclassified,
    residential, living_street, service, road, track, and the five
    `_link` kinds; `route=ferry` ways that allow motor vehicles. Not:
    footway, path, cycleway, pedestrian, steps, bridleway, corridor,
    platform, construction, proposed, raceway, bus_guideway, escape,
    `area=yes` ways.
I11. **Access** (the most specific tag of `motorcar`, `motor_vehicle`,
    `vehicle`, `access` decides): `no`, `agricultural`, `forestry`,
    `military`, `emergency`, `bus`, `psv` = not a road. `private`,
    `destination`, `customers`, `delivery`, `permit`, `residents` = kept
    and flagged **restricted** (a route may begin or end there, never pass
    through). `highway=service` with `service=driveway` or
    `parking_aisle` is restricted too. Everything else: open.
I12. **Direction**: `oneway` = yes / true / 1 (forward), -1 / reverse
    (backward), no / false / 0 (both); without the tag: forward for
    `highway=motorway`, `motorway_link` unless `oneway=no`, and for
    `junction=roundabout` / `circular`; both ways otherwise
    (`reversible` / `alternating` count as both).
I13. **Kept per road**: its class, `maxspeed` in km/h as tagged (a plain
    number; `<n> mph`; `walk` = 7; `none` = 0 with the flag unlimited; a
    value it can't read = unknown), flags (roundabout, link, ferry, toll,
    tunnel, bridge, unpaved - `surface` / `tracktype` -, restricted),
    `name`, `ref`, and on links `destination` and `destination:ref`. The
    file holds attributes, not travel times: the router owns the speed
    model.
I14. **Kept per node** that roads use: a barrier a car cannot pass
    (`barrier` = bollard, block, jersey_barrier, chain, debris, log,
    cycle_barrier, turnstile, stile, kissing_gate, sump_buster,
    bus_trap, planter - unless the node's own access tags of rule I11 say
    yes; `gate` and `lift_gate` are passable unless the node's access is
    `no` / `private`): roads do not connect through it.
    `highway=traffic_signals`, `stop`, `give_way`, `mini_roundabout`,
    `motorway_junction` (with its `ref` and `name`: the exit number).
I15. **Turn restrictions**: relations `type=restriction` with
    `restriction` or `restriction:motorcar` / `:motor_vehicle` = `no_*` or
    `only_*` (left_turn, right_turn, straight_on, u_turn; no_entry,
    no_exit), a `from` way, a `to` way and a `via` node. Skipped: an
    `except` that names motorcar or motor_vehicle, conditional
    restrictions, members that are not there. A `via` way: kept if the
    file's layout can hold it, else counted (`done`'s `"via_way_skipped"`)
    - said in `nav-road-file.md`.
    Also skipped, and counted in `done`'s `"restr_skipped"` - each would
    put a wrong ban into the graph, and a wrong route is worse than a
    missing ban: (a) a relation with a member way that does not END at
    the via node (the via somewhere along the way, or met more than once
    by it, a closed way's two ends apart): it does not say which side is
    meant, and applied to both it forbids driving straight on - unless
    that way is one-way and so gives exactly one edge for its role
    (arriving, for `from`; leaving, for `to`) and is not also the other
    member; (b) a
    `no_u_turn` between two different ways that turns by less than 90
    degrees at the via node: not a U-turn but a mapping mistake that
    closes the road ahead (New Zealand has two: relations 15048873 and
    15048874 on Sartors Avenue); (c) a relation whose `from` x `to`
    pairs number more than 32; (d) a relation with more than 64 members,
    or one that a member way missing the via leaves without a `from` or
    without a `to` (a stray member beside a good one of the same role
    is passed over and the relation kept). New Zealand: 9 skipped (2 of
    b, 7 of d), 5,241 kept.
I16. **Driving side**: the file's flag `left` (left-hand traffic) is the
    majority direction of the extract's roundabout ways (clockwise =
    left); no roundabout: right. No country table.

## 4. The road file (rules F1 - F9)

F1. Little-endian, fixed-width fields, no struct written as memory: a file
    made on one platform is read on every other (a file compiled on a PC
    and copied into a Pi's `roads/` works).
F2. The **preamble**, 256 bytes, the one part every side reads:

| Offset | Bytes | What |
|---|---|---|
| 0 | 8 | magic `KRROADS` + `\n` |
| 8 | 4 | u32 format version (`ROADS_FORMAT_VERSION`, 1) |
| 12 | 4 | u32 flags: bit 0 = left-hand traffic; others 0 |
| 16 | 8 | u64 the file's size in bytes |
| 24 | 8 | i64 made at, Unix ms |
| 32 | 8 | i64 the extract's data time, Unix s (its `osmosis_replication_timestamp`; 0 = not said) |
| 40 | 16 | 4 x i32 bounding box of the roads kept: min lat, min lon, max lat, max lon, 1e-7 degrees. `min lon > max lon`: the box crosses the 180th meridian - the roads lie from `min lon` east to `max lon` (Fiji; New Zealand with the Chathams). The box is the narrowest one that holds every road (each piece's whole shape, its straight segments too): its outside is the longest stretch of longitude without a road. A tie: the box that does not cross; an end at -180 is written +180; a road on every longitude: -180 .. 180 |
| 56 | 8 | u64 nodes of the road graph |
| 64 | 8 | u64 directed edges |
| 72 | 8 | u64 total road length, metres |
| 80 | 8 | u64 names (distinct strings, the empty one not counted) |
| 88 | 8 | u64 turn restrictions kept (relations) |
| 96 | 28 | 0 |
| 124 | 4 | u32 CRC-32 (zlib's) of bytes 0 - 123 and 128 - 255 |
| 128 | 128 | the region's name, UTF-8, NUL-padded (at most 127 bytes, cut at a character) |

F3. A reader refuses a file whose magic, version, size (must equal the
    file's real size) or CRC is wrong, with a sentence: "not a road file",
    "made by another version - add the extract again", "cut short",
    "damaged".
F4. **A road file is somebody else's file too** (copied from elsewhere):
    the reader checks every offset, count and index it takes from the file
    before using it, at open (the section table) and at use; a bad one
    makes that call fail, never a crash, a hang or a read outside the
    mapping. Opening is O(1): no pass over the file, no allocation that
    grows with it (the whole of a country opens at once). No call
    allocates by a size taken from the file without a bound of the
    format's own: an edge's shape is at most the 2,000 points an OSM way
    can have, and a longer one fails before anything is allocated; a
    text is at most 255 bytes; a node's list of edges or restrictions at
    most 4,096 (`NODE_MAX_LIST`; the most in New Zealand is 11) - a node
    with more reads as a dead end.
F5. The file is read through a memory mapping, in place; resident memory
    is what the routes touched. Graph nodes and their edges are stored in
    an order that keeps neighbours on the ground near each other in the
    file (a space-filling curve), so a local route touches few pages.
F6. Node positions are kept exactly (1e-7 degrees, as OSM has them): a
    later version can join two regions at nodes of equal position.
F7. What the reader gives the router (the API is A1's, in
    `include/roads_file.hpp`, reviewed before part B starts; it must give
    at least this):
    - the preamble's values;
    - the road positions nearest a point: the k nearest within r metres,
      each an edge, how far along it, the point on it, the distance;
    - a node's position and flags (rule I14) and its exit `ref` / `name`;
    - a node's outgoing and its incoming edges: the other node, the
      length (0.1 m or finer), class, maxspeed, flags, name and ref
      (ids), `destination` texts, an identity that is equal for the two
      directions of one piece of road, and the edge's shape as points (for
      drawing, snapping and turn angles);
    - the turn restrictions at a node: (from edge, to edge, no / only);
    - a string by id (UTF-8, third-party text: the page escapes it).
    Read-only and safe to use from several threads at once.
F8. An edge runs from one graph node to the next: a graph node is a
    crossing or meeting of roads, a dead end, a barrier of rule I14, or a
    point where a road's attributes change. A closed way (a roundabout
    drawn as one ring) and two edges between the same two nodes are kept
    as they are (never merged).
F9. Sizes measured before the format was fixed (the job's trial reader,
    2026-12-18; New Zealand's extract of 408 MB): 506,150 road ways,
    6,066,329 road points, 745,675 graph nodes, 857,810 road pieces,
    55,266 names; a plain file 56 MB (shape 24, graph 24, the rest 8).
    As built: 61.1 MB (821,949 nodes, 930,403 pieces, 1,754,989 edges,
    185,151 km; an index for the nearest road that needs no pass at open,
    shape offsets for O(1) shapes, the nodes of rules I14 / I15 the trial
    did not have) - `nav-road-file.md` section 5 has the sections.

## 5. The store (rules S1 - S18)

S1. `roads/` (made at start) holds: `<id>.kroads` (a region),
    `<id>.osm.pbf` (an extract waiting or being compiled), `<id>.upload`
    (an upload in flight), `<id>.kroads.part` (+ `.tmp`: the importer's
    output), `<id>.try` (rule S9), `tmp-<id>/` (the importer's `--tmp`).
    Anything else is left alone.
S2. **Id**: from the file name. The stem (the name without `.osm.pbf`,
    or without `.pbf` when there is no `.osm`), less a trailing
    `-latest`, lower-cased, every character outside
    `[a-z0-9._-]` replaced by `-`, a leading `.` or `-` replaced by `x`,
    cut to 48; empty = refused. `New-Zealand-latest.osm.pbf` ->
    `new-zealand`. The region's **name** is that id.
S3. A region is in one **state**: `uploading`, `queued`, `preparing`,
    `ready`, `failed`. One importer runs at a time; the others wait in the
    order they came.
S4. `POST /roads_upload/<name>` (the raw file as the body,
    `Content-Length` required; `<name>` ends `.pbf` and is otherwise as
    an MBTiles upload's name - *offline-maps.md* section 5, fine rule 4):
    behind the gate of *offline-maps.md*
    section 5 as it stands (the `X-Kraken-Offmap: 1` header, Host /
    Origin, the token when set; the same answer headers). Written to
    `<id>.upload`, renamed `<id>.osm.pbf` when all of it is there, then
    200 with the id as text; the compile goes on by itself and is told
    by the state. Refused: 400 a bad name; 409 a region of that id is
    uploading, queued or preparing (`ready`: rule S7; `failed`: the new
    upload takes the row's place); 411; 415 not an OSM extract - seen
    from the first bytes (4 bytes big-endian length under 64 KiB, then a
    blob header naming `OSMHeader`), so a wrong file is refused at its
    start, not after gigabytes; 507 not enough room (rule S6); 503 an
    upload is running (one at a time) or more than `ROADS_MAX_REGIONS`
    (16) regions. The socket is paused while the disk is behind (the
    pattern of `/maptiles_upload`); nothing of the store runs on the uWS
    loop thread but handing over. A refusal is answered at once, and the
    rest of the body is still read and dropped; the receiver does not
    close the connection after it: a browser reads no answer before it
    has sent its whole body, and a connection closed under it shows as a
    network error, not the sentence - and a close in the read that
    brought the body's end loses an answer that is still being written
    (a small body sent with its headers). Only a request without a
    usable length is closed at once. The checks' order: the name, the
    row's state, the room, then the first bytes (so a probe of a few
    bytes still gets 409 / 503 / 507).
S5. An upload that ends early (the tab closed, the network) removes its
    `<id>.upload`; the region's row goes.
S6. **Room**: an upload is taken only if the drive's free space is at
    least `Content-Length` x `ROADS_SPACE_FACTOR` + `ROADS_FREE_RESERVE`
    (512 MiB). The factor covers the extract, the importer's files on
    disk and the road file: 2.5 (measured on New Zealand: the extract
    plus the importer's peak on disk is 2.22 times the extract at a
    64 MiB budget, 460 MB of sorted runs for a 408 MB extract). What
    the extracts already queued or preparing will still need counts as
    used.
S7. An upload of an id that is `ready`: allowed; the old road file stays
    in use until the new one is ready, then is replaced in one step
    (`fs_replace`). If the new one fails, the old one stays.
S8. The importer is started through `kproc` (its own executable, rule I1,
    with `--name <id>`, `--mem-mb` = an eighth of the machine's RAM kept
    within 128 .. 2048 (measured on a Pi 4 with 1 GB that was receiving
    five channels, `nav-road-store.md` *On a Pi 4*: run by hand at a
    quarter, 226 MB, 11 - 70 sets of samples were lost across New
    Zealand's compile, at 128 and at 64 MB none; the smaller budget cost
    4 s of 93), `--tmp roads/tmp-<id>`, `--threads 1`); its
    stdout is read for rules I3 / I4. Exit 0 and a preamble that passes
    rule F3: `<id>.kroads.part` becomes `<id>.kroads`, the extract and
    `tmp-<id>/` are deleted, state `ready`. Any other exit: everything of
    that attempt is deleted, the extract too, state `failed` with the
    importer's `error` sentence (none given: "Preparing failed"). A test
    may name a stand-in importer with the environment variable
    `KRAKEN_ROADS_IMPORTER` (a path; same arguments). Only the
    `progress` and `error` lines are used (a line over 4096 bytes is
    dropped, the `done` line is not trusted: the road file's own preamble
    is); an `error` sentence is cut to 200 characters, control characters
    removed. An importer that prints no `progress` line for 30 minutes
    (`KRAKEN_ROADS_SILENCE_S` for tests) is stopped: `failed`,
    "Preparing made no progress - add the file again".
    The importer is the running executable itself (Linux:
    `/proc/self/exe`, so a rebuilt file on disk changes nothing),
    started with `--stop-with-parent` (rule I1). An importer that cannot
    be started: the extract is **kept**, state `failed`, "Preparing
    can't start - restart the receiver" (the next start queues the
    extract again, rule S11; Delete removes it). An importer that ends
    as stopped (exit 5, or ended by SIGTERM / SIGINT / SIGHUP) when the
    store did not stop it: if the receiver is being stopped (the same
    signal reached both: a shutdown, `pkill`, a closed console), as rule
    S14 - the extract kept, the count taken back; otherwise a stop in
    the middle (rule S9) - the extract and the count stay and the
    compile is queued again (its next start finds the count, so a second
    such end is the last).
S9. **A stop in the middle** (the receiver stopped, the power went): the
    extract is still there, so the next start compiles it again from the
    beginning. `<id>.try` counts the starts of a compile (written before
    the importer starts, removed when it ends, however it ends); a start
    that finds the count at 2 does not try a third time: the extract is
    deleted and the region is `failed` with "Preparing stopped twice - add
    the file again". Leftovers (`*.upload`, `*.part`, `*.tmp`, `tmp-*/`
    without a compile running) are removed at start. A compile that the
    start finds waiting begins no sooner than 5 s after the start (the
    importer of a receiver that died may still be ending, rule I1).
S10. A `failed` region is a row until it is deleted or the receiver
    restarts (it is not kept on disk).
S11. Files put into `roads/` by hand: a `<id>.kroads` that passes rule F3
    is a `ready` region (one that does not: `failed` with rule F3's
    sentence, and Delete removes the file); a `<id>.osm.pbf` is queued as
    if uploaded. Seen at start and at every `GET_ROADS`. A `.kroads` file
    whose name is not a valid id is left alone and not listed. A region's
    `name` is its id (the preamble's name is not used).
S12. **State** `{"roads":{...}}` on the control topic: in the connect
    sync, after every change, at most once a second while a region
    uploads or is prepared, and in answer to `GET_ROADS`:

```json
{"roads":{
  "seq": 7,
  "regions": [
    {"id": "new-zealand", "name": "new-zealand", "state": "ready", "why": "",
     "pct": 100, "stage": "", "bytes": 58812345, "osm_date": "2026-12-15",
     "created_ms": 1797400000000, "bbox": [-47.29, 166.43, -34.39, 178.55],
     "km": 412345, "left": true}
  ],
  "free_bytes": 20123456789, "max_regions": 16,
  "ack": {"req": "k3j9x", "ok": true, "error": ""}
}}
```

    `regions` sorted by `name`, then `id`. `pct`: `uploading` = bytes
    received of the length; `preparing` = one figure for the whole
    compile, never falling (the stages weighted as A1 measured them);
    100 when `ready`; 0 otherwise. The weights: scan 17, nodes 53, build
    29, write 1 (New Zealand, 2026-12-20). `stage`: `scan` / `nodes` / `build` /
    `write` while `preparing`, else `""`. `bytes`: the road file's size
    (`ready`), the extract's (`uploading`: its full length; `queued`,
    `preparing`), 0 (`failed`). `osm_date`: `YYYY-MM-DD` (UTC) of the
    extract's data time, `""` when not said or not ready. `bbox` in
    degrees (min lat, min lon, max lat, max lon; `min lon > max lon` =
    across the 180th meridian, rule F2), `km` the total road
    length: `ready` only, else `[]` and 0. `why`: a sentence for the user
    (`failed`; and on a `ready` region whose newer extract failed to
    compile, rule S7, that failure's sentence - until the next upload of
    the id, a delete or a restart). `ack` only in the broadcast that answers a command;
    a page acts only on its own `req`. `seq` grows with every broadcast.
    All text is plain text: the page escapes it.
S13. **Commands**, page-only like `OFFMAP_*` (through
    `ControlHandler::handle_page_message`; never from the replay, the
    assistant, scanners or test transmissions; never persisted; allowed
    during a playback - road data is not signal data):
    `ROADS_DEL:{"req":"<1-32 of [A-Za-z0-9]>","id":"<id>"}` removes the
    newest thing of the region. A road file in use with a newer extract
    on the way over it (uploading, queued or preparing - rule S7): only
    what is on the way goes (the upload cut, the compile stopped, the
    extract and the attempt deleted) and the region is `ready` again
    with its old file, untouched. Otherwise the region in any state: an
    upload is cut (its request is answered 409), a compile is stopped
    (the importer is told to stop, then killed after 3 s), every file of
    the id is deleted. `GET_ROADS` (a query command,
    from anyone): look at the folder again, broadcast the state. A
    refused command is answered with an `ack` only when it had a usable
    `req`.
S14. `roads::start()` in `main()` beside `offmap::start()`;
    `roads::stop()` tells a running importer to stop, waits at most 3 s,
    kills it, and leaves the extract for the next start (rule S9 does not
    count a stop asked for by the receiver itself: the count is taken
    back).
S15. **For the router** (part B): `roads::ready()` gives the ready
    regions (`id`, path, a generation number that changes when the file
    does). Before a ready file is deleted or replaced the store calls the
    hook set with `roads::set_release_hook(fn(id))` and waits for it to
    return: the router closes its mapping of that region there (Windows
    cannot delete a mapped file).
S16. During a playback nothing changes: uploads, compiles and deletes
    work as always.
S17. An older page ignores the `roads` key; a newer page on a receiver
    that never sends it shows no Road data part.
S18. Log lines: one line to stdout when an upload starts, a compile
    starts and ends (the region, the seconds, the size); faults to
    stderr. Never the path of the user's home, never a position.

## 6. The page: the Road data part (rules P1 - P10)

Where: the Offline maps panel (Layers -> Tools -> Offline maps), a part
**Road data** below the saved maps' parts, shown when the receiver has
sent a `roads` message.

P1. The words (short - `docs/dev/sidebar.md` *Text length*; a tooltip one
    sentence, a `?` tip at most three):

| Where | Text |
|---|---|
| The part's heading | Road data |
| Its `?` tip | Directions need road data for your region. Download an OpenStreetMap extract (.osm.pbf), then add it here. The receiver prepares it once. |
| Button | Get an extract - tooltip: Opens Geofabrik's download page in a new tab. |
| Button | Add file - tooltip: Add a downloaded .osm.pbf file. |
| No region | No road data yet. |
| A ready row | `<name>`, and under it `<size>` · roads of `<osm_date>` (no date: without the last part) - two lines, as the saved maps' rows |
| Uploading | Uploading `<pct>` % |
| Waiting | Waiting |
| Preparing | Preparing `<pct>` % |
| Failed | Failed: `<why>` (in the warning colour, as the third line below) |
| A ready row whose newer file failed (rule S12's `why`) | a third line: Old file kept: `<why>` |
| Row buttons | Show (ready: fits the map to the region's box) · Delete (ready, failed) · Cancel (uploading, waiting, preparing) |
| Delete asks | Delete road data "`<name>`"? / Directions in this region stop working. - button Delete |
| Cancel asks nothing | |
| A refused upload | the receiver's sentence, in the part, until the next action |

P2. **Get an extract** is a plain link (`https://download.geofabrik.de/`,
    `target=_blank`, `rel="noopener noreferrer"`); the page fetches
    nothing from that host.
P3. **Add file**: the browser's file picker (`.pbf`), then one `fetch`
    `POST` of the file itself as the body (streamed from disk by the
    browser; never read into memory by the page). Progress is the
    receiver's (`uploading` `pct`), so every open page shows it. The page
    looks at the file's first 64 KiB with the receiver's own test first:
    a wrong file is refused before anything is sent.
P4. **Cancel** of this page's own upload sends `ROADS_DEL` and aborts the
    request at its answer (before the receiver lists the upload: the
    abort alone); of anything else just `ROADS_DEL`. A region that was
    ready stays ready (rule S13): Cancel never takes away road data that
    works.
P5. No optimistic rows: the list is drawn from the receiver's state only.
    The one thing the page adds is its own upload's row from the press of
    Add file until the receiver's state has that id (a large file's first
    state can take a moment), marked "Uploading 0 %".
P6. A page closed during its upload: the upload ends (rule S5). The part
    says nothing about it later; leaving the page while its own upload
    runs asks the browser's own "leave?" question (`beforeunload`).
P7. Names, `why` and every other text from the receiver are escaped.
P8. The panel's own look: the rows, buttons, fold and help of the parts
    above it (no new style of control); palette tokens; `icon()` for
    pictograms.
P9. Works on the phone layout and at the panel's narrowest width; a row's
    buttons are reachable by keyboard.
P10. The part's root element has the id `off-roads`, and the page has a
    function `offRoadsOpen()` that opens the Offline maps panel and
    brings the part into view (part C calls it: rule C1). It leaves
    drive mode first (drive mode hides the map's panels, and adding a
    file is not for the road).

## 6a. Downloading road data (rules S19 - S31, P11 - P20; 2026-12-21)

The user's words, 2026-12-21: "I don't want the user to have to go to a
webpage and manually download a file first. They should be able to search
for it, and install it just like we do with offline map data."

**Who fetches.** The extract server (Geofabrik) sends no
`Access-Control-Allow-Origin` (checked 2026-12-21 on its index and on an
extract, with and without `Range`), so a page cannot fetch from it. The
**receiver** downloads the extract itself - on a page's command only, like
`UPDATE:` and `SUBMIT_*`. This is not a tile and no provider key is
involved: the rule "tiles are fetched by the browser" stays as it is.
A receiver without internet keeps **Add file** (rules P3, S4).

S19. **The catalogue**: the extract server's region index, a GeoJSON
    file (`ROADS_CATALOG_URL`, default
    `https://download.geofabrik.de/index-v1.json`; the environment
    variable `KRAKEN_ROADS_CATALOG` replaces the address - a mirror, the
    tests; never settable from a page or a command). Fetched only when a
    page asks (rule S22), on a thread of its own (never the uWS loop;
    the importer's jobs and `ROADS_DEL` do not wait behind a fetch), at
    most `ROADS_CATALOG_MAX_BYTES` (16 MiB); kept in memory and as
    `roads/catalog.json`; a copy younger than `ROADS_CATALOG_MAX_AGE_S`
    (7 days: the list of regions hardly changes, an extract's size and
    date are asked for at the pick, and the real server took 5 - 20 s
    for the list on 2026-12-21) is used without a request, an older one when the fetch fails
    (told: `stale`). Taken from each feature: `properties.id`, `.name`,
    `.parent`, `.urls.pbf` and the outline; at most `ROADS_CATALOG_MAX`
    (2000) entries; an entry without an id, a name or a usable address
    is left out; a file that is not such a list is "no catalogue".
S20. **Whose addresses.** An extract's address is used only when it is
    `https` on the catalogue's own host (the override's scheme and host
    when one is set). A redirect is followed at most 3 times and only to
    that host (the server sends `-latest` on to a dated file). The
    server's certificate is verified (the CA roots of `https_client`).
    No cookie, no referrer; `User-Agent: kraken_doa`. Nothing of the
    station, the user or a position is in any request.
S21. **Ids and names.** A downloaded region's id is the catalogue id
    with `/` as `-`, then rule S2's cleaning (`us/georgia` ->
    `us-georgia`, never the country's `georgia`); its **name** is the
    catalogue's name (`New Zealand`), kept with the region so that it
    survives a restart and a recompile; its catalogue id is kept the
    same way and sent as `src` in the state (uploaded regions: `""`).
S22. **Commands** (page-only, as rule S13: never from the replay, the
    assistant, scanners or test transmissions; never persisted; allowed
    during a playback):
    - `ROADS_CAT:{"req":"..","at":[lat,lon]}` (`at` optional): answered
      to the asking page alone with
      `{"roads_cat":{"req":"..","ok":true,"date":"YYYY-MM-DD","stale":false,"list":[{"id","name","parent"}...],"here":["<id>"...]}}`
      - `list` every entry (the page filters it; no request per key
      press); `here` the ids whose outline holds `at`, the smallest
      region first (by the outline's area), `[]` without `at`. No
      catalogue: `"ok":false,"error":"<sentence>"`.
    - `ROADS_ASK:{"req":"..","id":"<catalogue id>"}`: one `HEAD` of the
      extract; answered to the asking page with
      `{"roads_ask":{"req":"..","ok":true,"id":"..","bytes":N,"date":"YYYY-MM-DD","need_bytes":M,"fits":true,"why":"","outline":[[[lon,lat]...]...]}}`
      (`date` from `Last-Modified`; `need_bytes` = rule S6's sum;
      `fits` false with `why` when the room or `ROADS_MAX_REGIONS`
      forbids it; `outline` the entry's outer rings thinned to at most
      2000 points in all).
    - `ROADS_GET:{"req":"..","id":"<catalogue id>"}`: starts the
      download; `ack` in the `roads` broadcast.
S23. **The download**: one at a time (a second `ROADS_GET` is refused:
    "A download is already running"); on a thread of its own, never the
    uWS loop. The region's state is **`downloading`** (`pct` = bytes of
    the length, `bytes` = the length) and the state is broadcast as for
    an upload. Written to `<id>.upload`; when all of it is there the
    first bytes get rule S4's test, the file becomes `<id>.osm.pbf` and
    everything after is an upload's path, unchanged (`queued`,
    `preparing`, `ready`; rules S7 - S11). The same refusals as an
    upload, as sentences: no length sent by the server, the room (rule
    S6, with the length the server gave), the region count, a region of
    that id already on the way.
S24. **A break in the connection** is met by asking again with `Range`
    from the bytes held, when the server still gives the same file (the
    same `ETag` - else `Last-Modified` - and total), else from the
    start: after 2 s, doubling to 60 s, at most `ROADS_GET_RETRIES` (8)
    times in a row (a block received sets the count back). Then the
    region is `failed` with a sentence and its part file is removed.
    A request that gets no byte for `ROADS_GET_TIMEOUT_S` (60) is a
    break. 4xx / 5xx other than 429 / 503: failed at once, the status
    said. 429 / 503: the `Retry-After` (at most 120 s), counted as a
    break.
S25. **Cancel** is `ROADS_DEL` (rule S13), within 2 s: the request is
    cut, the part file removed; a region that was ready stays ready
    (rule S7). A receiver stopped during a download does not resume it:
    the part file is removed at the next start and the row is gone.
S26. **Newer data** for a region that is ready is the same
    `ROADS_GET`: the old road file stays in use until the new one is
    ready (rule S7).
S27. The download writes no faster than the drive takes it (its thread
    writes each block before it reads the next), and reads the network
    in blocks of at most 1 MiB.
S28. The `roads` state gains `"get":1` (this receiver can download),
    a region's `"src"` (rule S21) and the state `downloading`. A page
    shows the download controls only with `"get":1` (an older receiver:
    today's part). An older page (a1df3be5's, seen 2026-12-21) shows no
    row for a region that is `downloading`; the row appears when the
    file is there (`queued`). Nothing else changes for it.
S29. Log lines (rule S18): one when the catalogue was fetched (the
    entry count), one when a download starts, ends, is retried (the
    reason) or fails; never a position (`at` is not printed).
S30. Windows and macOS build the same code (`net_compat.hpp`,
    `utils/tls_compat.hpp`; byte counts `int64_t`). Docker: the image
    already carries CA certificates for Send IQ - check, don't assume.
S31. Tests never load the real server beyond: its index, `HEAD`s, and
    one extract under 2 MB once per run of the final suite. Everything
    else runs against a local stand-in given by `KRAKEN_ROADS_CATALOG`.

P11. The part's order: its heading and `?`, the regions' rows (rule
    P1; none: "No road data yet."), the search (rule P12), then **Add
    file** and **Get an extract** as today - what the receiver has
    comes first, getting more after it. Words added (rule P1's lengths):

| Where | Text |
|---|---|
| The `?` tip (replaces P1's) | Directions need road data for your region. Find the region and download it; the receiver prepares it once. Without internet at the receiver, add an .osm.pbf file. |
| The search field's placeholder | Country or region |
| Above the suggestions | At this map view |
| A result | `<name>`, under it the names above it in the catalogue, nearest first, joined by `, ` |
| A picked result | adds `<size>` and the button **Download**; while the size is asked: Checking |
| A picked result that does not fit | the receiver's sentence in place of the button |
| A result that is already a region (in the list) | under its name: Ready, or its state's words as rule P1 |
| A picked result that is a ready region | Up to date - or, when the server's file is more than a day newer than the region's `osm_date`: Newer data of `<date>` and the button **Update** |
| Nothing found | No region of that name. Press Enter to search for a place. |
| No catalogue | the receiver's sentence, e.g. "The receiver has no internet connection." - and under it: Add a file instead. |
| An old list in use | List of `<date>` |
| The list on its way | Getting the region list |
| Downloading | Downloading `<pct>` % |
| Under the list | Extracts by Geofabrik. Data © OpenStreetMap contributors. (both names links, `target=_blank`, `rel="noopener noreferrer"`) |

P12. **The search**: the catalogue is asked for (`ROADS_CAT` with the
    map view's middle as `at`) when the field first gets the focus, or
    when the part was opened by the directions' question (rule P10's
    `offRoadsOpen()`) - not before: opening the Offline maps panel
    sends nothing to the extract server. While the list is on its way
    (the real server took 5 - 20 s for it on 2026-12-21) the part says
    "Getting the region list" under the field, and what is typed
    meanwhile is answered when the list is there - never "No region of
    that name" before it. Before anything is typed the
    part lists `here` under "At this map view" (at most 4). Typing
    filters `list` in the page (every word typed must start a word of
    the name or of a parent's name; case and accents ignored; at most
    8 results, an exact name first, then by depth) - no request. **Enter**
    with no result asks the geocoder for the place by *map-search.md*'s
    rules as they stand (the same address setting, on Enter only, at
    most one request a second) and lists the regions that hold the
    first result's point (`ROADS_CAT` with that `at`), saying the place
    found.
P13. **Picking** a result asks its size (`ROADS_ASK`) and draws the
    outline on the map (the drawing of *offline-maps.md*'s place
    outline; gone when another is picked, the field is cleared or the
    panel closes); the map is not moved. The picked card is brought
    into view whole, its **Download** included (a phone's panel is a
    few rows high). A suggestion (not a typed result) for a region the
    receiver already has, in any state, is left out: its row is right
    above.
P14. **Download** / **Update** send `ROADS_GET`, let the pick go (its
    card and outline are gone) and empty the search field (its results
    are gone; the suggestions are back): from then the region's row among
    the rows is the only place that shows it (rule P5: no optimistic row
    beyond "Downloading 0 %" until the state has the id), with **Cancel**
    there (rule P4's `ROADS_DEL`). A picked card's close button only
    lets the pick go; it never stops a download. Nothing depends on this
    page staying open.
P15. From a fresh browser with no road data: the directions' question
    (rule C1) -> Open Offline maps -> the first suggestion's
    **Download** is on the screen without scrolling at 400 x 800 and
    reached with two presses (the suggestion, Download).
P16. Rules P7 - P9 hold for all of it (escaped text; the panel's own
    controls; the phone layout; the keyboard: the field, the results
    with the arrow keys and Enter, the buttons).
P17. With `"get":1` absent the part is today's, word for word.
P18. A failure's sentence stays on the row until the next action on it
    (rule P1's Failed); Download on a failed row starts again.
P19. A region's row shows its **name** (rule S21) - `New Zealand`, not
    the id; Delete's question names it.
P20. The outline, the catalogue and the size are never stored by the
    page; the search text is not kept over a reload.

### Add file on a slow or broken link (rules S32 - S33, P21; 2026-12-21)

The user, 2026-12-21: his first Add file of New Zealand's extract (408 MB,
from a browser on another device) ended with "Not added - the connection
to the receiver ended"; after a reload it worked. Reproduced the same day
with a sender that delivers under 160 kB in 10 s: the web library ends a
request body that comes slower than 16 kB/s over 10 s, or stalls that
long, and the page had no way on but picking the file again. What made
his sender stall is not known (no log of it was kept).

S32. **A slow sender is kept.** `/roads_upload` does not end an upload
    for its speed: only `ROADS_UPLOAD_IDLE_S` (120) seconds without a
    single byte of the body end it (rule S5 then; the library's timer
    counts in 4 s steps, so 120 - 125 s after the last byte) - from the
    request's head on, and while the socket is not paused for the
    drive. Cancel
    (rule S13) frees the one upload slot at any time.
S33. When an upload ends early the store keeps, for that id, how far it
    came: the `roads` state carries
    `"cut":{"id":"<id>","got":N,"of":M}` in the broadcast that follows
    (once; no row is kept: rule S5 stands).
S34. **A new try takes a stalled upload's place.** A link that broke
    leaves the receiver holding the old request until its timer ends
    it; the page's next try of the same file must not wait for that.
    An upload request for the id that is uploading, whose upload has
    received no byte for `ROADS_UPLOAD_STALE_S` (5) seconds, ends the
    old request (rule S5; no `cut` for it) and is taken as a new upload
    by rule S4's checks. Before those 5 s it is refused as today (409),
    and so is an upload of another id (503): a second tab does not
    break an upload that is running.
P21. An upload whose request fails (no answer from the receiver) is
    tried again by the page by itself, from the start, at most twice,
    2 s and 5 s later, saying "Trying again" on its row. A 409 / 503
    answer to a try while the receiver's state shows that same id
    uploading is not a try: the page asks again every 3 s, for at most
    15 s (rule S34 lets it in). After that:
    "Upload stopped" - with what the receiver saw when it said so
    ("after 120 of 408 MB"), or "the receiver was not reached" - and a
    button **Try again** that sends the same file without the file
    picker. A file that can no longer be read (moved, changed) says
    "The file changed - choose it again." instead.

### After the review of the download (rules S35 - S42, P22 - P24; 2026-12-21)

An independent review of the download's code (branch nav-h at ca53f188,
tests against a stand-in at the wire) found what follows; each rule
names what was seen. The real server was checked the same day with
header-only requests: it sends an `ETag` and honours `If-Range`.

S35. **`ROADS_GET` is answered at once, and the row is there from the
    answer on.** What needs no request - the id is in the catalogue, no
    download is running, the region count, a region of that id on the
    way - refuses with the `ack`. Otherwise the region's row exists
    (`downloading`, 0 %, `bytes` 0 until the server said the length)
    before the first request goes out, and the `ack` says ok. What the
    server's first answer forbids (no length, the room of rule S6, a
    404, a certificate) makes the region `failed` with its sentence
    (rule P18; a region that was ready: rule S26, the old road file
    stays in use). So **Cancel works from the press on** (rule S25) -
    during the name lookup, the connect and the `HEAD` too. (Seen: a
    Cancel 1 s after Download was answered "No such region" and the
    download then ran to `ready`.)
S36. **A break is a break.** A certificate failure is only the
    certificate check's own verdict (the chain, the name, the dates). A
    connection that is closed, reset or answered with something else
    during the TLS handshake is a break of rule S24 and is tried again.
    (Seen: at 3 of 17 MB a reset before the handshake failed the
    download with the certificate's sentence and removed the part.)
    The sentences:

| What | Sentence |
|---|---|
| The certificate's dates do not hold now | The server's certificate is not valid now - check the receiver's clock. |
| Another verdict of the check | The server's certificate can't be checked. |
| An answer that is not HTTP, or a head too large | The server's answer was not understood. |
| No route, no name, refused, timed out | (as today) |

S37. **A resume takes the same file only.** The request carries
    `If-Range` with the validator held (the `ETag`, else
    `Last-Modified`); a 206 is taken only when its validator and total
    are the ones held, as a 200's are compared - otherwise from the
    start. (Seen: with no `ETag`, a 206 of another `Last-Modified` was
    appended and the importer got a mix of two files.)
S38. **A cancelled download's thread is harmless.** A thread that
    outlives its Cancel (a name lookup can't be cut short) touches no
    file and no state of a later upload or download of that id when it
    ends. A Download pressed while it still lives either works or is
    refused with "The last download is still stopping - try again."
    (Seen: 11.5 s after a Cancel the old thread removed a new upload's
    `<id>.upload`; the upload ended 500 after all its bytes.)
S39. **Stopping the receiver** waits at most 3 s for the fetching part,
    whatever it is doing; what is left behind touches nothing after
    that, and the exit is clean (no crash, no sanitizer report). (Seen:
    19 s in a name lookup, 42 s reading a list.)
S40. **Bounded work per answer of the list's server.** The list's fetch
    has a deadline of `ROADS_CATALOG_TIMEOUT_S` (120) and a size
    request's chain of redirects one of `ROADS_ASK_TIMEOUT_S` (30), on
    top of the limit per silent stretch. Reading a list takes time
    linear in its size (a name is cut to its length before it is
    rewritten); an outline is thinned in bounded time (an entry with
    more than `ROADS_OUTLINE_IN_MAX` (100,000) points gets its bounding
    box as outline) and the work looks at the stop flag. The worst
    16 MiB list is read in under 10 s on the dev machine, and no page's
    command waits longer than the deadlines for another's. (Seen: a
    3 MiB name 50 s; a 160,000-point outline 142 s; a head dripped at a
    byte per 2 s never ended.)
S41. The saved list is always usable at the next start (what is saved
    stays under the size the loader takes), and a saved copy that is
    not used says so in one log line.
S42. Smaller points, all seen in the review: an informational answer
    (1xx) is skipped, not taken as the answer; a `Content-Length` that
    does not fit is "no length", without an overflow; the idle limit is
    timed on the steady clock; `is_finite_value()`, not
    `std::isfinite`; `sock_loopback_fast_refuse` only for a loopback
    address (Windows: every other connect keeps its SYN retries).
P22. **The row follows the state.** The page's own "Downloading 0 %"
    row lasts until the `ack` (at once, rule S35) and no longer: no
    `ack` within 15 s removes it with "The receiver did not answer -
    try again". After the `ack` only the state draws the row. (Seen: a
    refusal that came after 20 s left the row until a reload, its
    Cancel saying "No such region".)
P23. Enter again after a place search that failed asks again.
P24. **One id, two origins.** A result or a pick shows a state word
    ("Ready", "Up to date", "Downloading") only when the receiver's
    region of that id has that catalogue id as its `src`. **Download**
    for an id held by a region of another origin (a file added, or
    another catalogue id) asks first - "Replace `<the row's name>`?",
    **Replace** / **Cancel**, the dialog of Delete's question. (Seen:
    a file added as `georgia` - the US state's own file name - was
    shown as the country's "Ready" and replaced by the country without
    a word. The common case: a region added as a file before, now
    downloaded by its name - one question, then the row has the name.)

## 7. Limits and constants (`include/config.hpp`)

`ROADS_CATALOG_URL`, `ROADS_CATALOG_MAX_BYTES` 16 MiB,
`ROADS_CATALOG_MAX` 2000, `ROADS_CATALOG_MAX_AGE_S` 604800,
`ROADS_GET_RETRIES` 8, `ROADS_GET_TIMEOUT_S` 60, `ROADS_UPLOAD_IDLE_S` 120,
`ROADS_UPLOAD_STALE_S` 5, `ROADS_CATALOG_TIMEOUT_S` 120,
`ROADS_ASK_TIMEOUT_S` 30, `ROADS_OUTLINE_IN_MAX` 100000
(section 6a).
`ROADS_FORMAT_VERSION` 1 (in `include/roads_preamble.hpp`, with the
preamble code every part shares: `roads::preamble_encode` / `_decode` /
`_read`), `ROADS_MAX_REGIONS`
16, `ROADS_FREE_RESERVE` 512 MiB, `ROADS_SPACE_FACTOR` 2.5,
`ROADS_IMPORT_MEM_MIN_MB` 128, `ROADS_IMPORT_MEM_MAX_MB` 2048.

## 8. The router (part B; rules R1 - R14)

`src/nav_router.cpp`, `include/nav_router.hpp`: a route between two
positions over one road file. Pure: no thread of its own, no globals; the
guidance engine (section 9) calls it on a worker thread.

R1. **Which region**: of the ready regions (`roads::ready()`), the one in
    which both ends find a road (rule R2) with the smallest sum of the two
    distances to the road. None has a road for the start: "No road data
    here - add a region in Offline maps". For the start but not the
    destination: "The destination is outside the road data".
R2. **Ends on the road**: each end is put on the nearest road position
    within `NAV_SNAP_START_M` (5 km) for the start and `NAV_SNAP_DEST_M`
    (25 km) for the destination - a transmitter can be far from a road,
    and the route then leads to the nearest point of a road. A restricted
    road (rule I11) is taken as an end. For the destination a motorway,
    a trunk road, their links and a ferry are taken only when no other
    road is within the distance (nobody stops on a motorway because the
    target is beside it). A road in a tunnel is taken as an end only
    when no road in the open lies within 20 m more than it (a fix does
    not come from inside a tunnel; a street above one does) - for the
    destination a road in the open of the same kind (minor for minor);
    a heading never picks the tunnel then either. The straight
    distance from the road to the destination is the route's `end_gap_m`.
R3. **The start's direction**: with a heading and a speed over 2 m/s the
    route begins in the direction the vehicle moves (the edge direction
    within 60 degrees of the heading); turning round at once is a U-turn
    with its penalty, not a free choice. Without them either direction.
R4. **Cost** is time: the edge's length over its speed - the smaller of
    the class's speed and `maxspeed` where tagged (the table is the
    router's, in `nav-router.md`: motorway 100 km/h down to service /
    track 15) - plus penalties: a turn (by its angle; across the oncoming
    side more than with it, by the file's driving side), a U-turn (large),
    traffic signals, stop / give way, an unpaved road and a ferry (their
    time times a factor), a toll nothing.
R5. **Never**: against a one-way; through a barrier of rule I14; a turn a
    `no_*` restriction forbids, or other than the one an `only_*`
    restriction allows; through a restricted road - such a road is used
    only in the stretch that leaves the start or reaches the destination.
R6. No preprocessing of the file, nothing written to disk. The search's
    memory is bounded by one constant (`NAV_SEARCH_MAX_NODES`); passing it
    or `NAV_ROUTE_MAX_S` (20 s) ends in "The route is too long to work
    out". A search can be cancelled from another thread within 50 ms.
R7. No path: "No route by road".
R8. **The route**: a line (points of the edges' shapes, the two ends cut
    at the road positions), its length (m) and time (s), `end_gap_m`, the
    region's id and driving side, and its **steps** (rule R9), each with
    the index of its point on the line.
R9. **Steps** - one per manoeuvre the driver must be told, none for a
    place where the road simply goes on:

| `type` | `mod` | When |
|---|---|---|
| `depart` | `n` `ne` `e` `se` `s` `sw` `w` `nw` | the first step: the direction the route begins in |
| `turn` | `slight_left` `left` `sharp_left` `slight_right` `right` `sharp_right` `uturn` | a crossing where the route does not go on as the same road, or goes on by a turn; also every change of direction of 50 degrees or more at a node where another road piece meets, whether or not the route could have taken that piece (a one-way against, a restricted road, a forbidden turn) |
| `continue` | `straight` | the road's name changes with a change of direction under 50 degrees and the new name is worth saying (not said for a name that merely ends, for the name the driver was last told, nor for one the route keeps for less than 300 m) |
| `keep` | `left` `right` | a fork: two ways on, both nearly straight |
| `merge` | `left` `right` | from a link onto a motorway or trunk road, by a change of direction under 50 degrees (a sharper one is a `turn`) |
| `exit` | `left` `right` | from a motorway or trunk road onto a link, by a change of direction under 50 degrees (a sharper one is a `turn`, without `exit_ref`); `exit_ref` = the junction's `ref` (rule I14) when it has one |
| `roundabout` | `` | entering a roundabout; `exit_n` = which exit, counted in the direction of travel from the entry - every road that leaves the ring counts, a restricted one too, one that only enters does not; the step's road is the one taken at the exit. A route that begins on the ring has the step at its first point, with `depart` (whose `dist_m` is then 0), exits counted from there; one that ends on the ring has none |
| `ferry` | `` | onto a ferry |
| `arrive` | `left` `right` `` | the last step: which side the destination lies on (more than 10 m from the road; else ``) |

    Angles (the change of direction, degrees, by the shapes 15 m either
    side of the node): under 20 straight, 20 - 50 slight, 50 - 135 the
    plain turn, 135 - 175 sharp, over 175 a U-turn. A mini-roundabout is
    a crossing (turns). Two turns to the same side less than 25 m of
    road apart are one `turn` at the first one's place, by the line's
    whole change of direction (from 15 m before the first to 15 m after
    the second); within 30 m when together they turn the route round by
    150 degrees or more (across a median: a `uturn`). A step carries: `type`, `mod`, `at` (its point's
    index on the line), `dist_m` (from this step to the next), `name` and
    `ref` (the road taken after it), `dest` (a link's `destination`),
    `exit_ref`, `exit_n`.
R10. Two steps closer than 5 m of road are one (the second, with the
    first's place) unless both are turns.
R11. Deterministic: the same file, ends and heading give the same route.
R12. **Right against a reference**: on New Zealand's file, for 500 random
    pairs, the route's cost equals the cost found by a plain, slow search
    written apart from the router's (over the same file with the same
    costs and rules of R4 / R5, no heuristic, no early end) to 0.1 s.
R13. **Fast enough** (measured, in `nav-router.md`): trips of 20 - 40 km
    in New Zealand under 100 ms at the 95th percentile on the dev machine
    (the reference implementation's plain search: 10 ms median, 20 worst);
    the worst pair across the country said.
R14. Every text from the file (names, refs, destinations) is third-party
    text: passed on as it is, escaped by the page.

## 9. Guidance and its messages (part B; rules G1 - G22)

`src/nav_guide.cpp`, `include/nav_guide.hpp`, namespace `nav`: one
navigation at a time for the receiver, shared by every page (shared state
lives in the receiver).

G1. **Commands**, page-only like `OFFMAP_*` (never from the replay, the
    assistant, scanners or test transmissions; never persisted - decision
    8), each answered by a `nav` message with `ack`:
    - `NAV_GO:{"req":"<1-32 of [A-Za-z0-9]>","to":{"lat":<deg>,"lon":<deg>,"name":"<0-60 characters>"}}`
      - directions to a point (`name`: what the page calls it - a
      marker's or a search result's name; trimmed, control characters
      removed).
    - `NAV_GO:{"req":"..","to":{"est":<VFO id>}}` - directions to that
      VFO's estimated transmitter (*mobile-df.md*); the destination
      follows the estimate (rule G12). Refused without an estimate: "No
      transmitter estimate yet".
    - `NAV_STOP:{"req":".."}` - ends the navigation.
    - `GET_NAV` (a query command, from anyone): the `nav` message and,
      when there is a route, `nav_route` again.
    A `NAV_GO` while navigating replaces the destination. Refused: bad
    JSON / `req` / numbers (lat within +-90, lon within +-180, finite).
G2. **The position** is the station's (`StationInfo::resolve()`), read at
    each tick: its position, heading, speed and time. A fixed station
    gets its route too (a preview: nothing moves). A recording's playback
    moves the station, so guidance follows the recording - nothing is
    sent out or kept by navigation, so a playback does not stop it. No
    position (no fix yet; latitude and longitude both 0): state
    `no_position`; the route is worked out when a position comes. A
    position that is not finite or outside +-90 / +-180 is no position;
    a heading that is not finite is none (any other is taken modulo
    360); a speed that is negative or not finite is unknown. No value
    from a position source or a command makes a loop run long.
G3. A tick every 500 ms (`NAV_TICK_MS`). The route search runs on its own
    thread; a tick never waits for it. Nothing here runs on the uWS loop
    thread but the command's hand-over; messages go out with
    `broadcast_json_message`.
G4. **`nav` message** on the control topic: at every tick while
    navigating, once when navigation starts or ends, in the connect sync,
    in answer to a command (with `ack`) and to `GET_NAV`:

```json
{"nav":{
  "seq": 812, "on": true, "route": 5, "state": "guiding", "why": "",
  "to": {"lat": -36.85, "lon": 174.76, "name": "Depot", "est": false, "vfo": -1, "stale": false},
  "pos": {"lat": -36.8612, "lon": 174.7581, "hdg": 87, "off_m": 4},
  "left_m": 12340, "left_s": 780,
  "next": {"i": 3, "dist_m": 320, "type": "turn", "mod": "left", "name": "Karangahape Road",
           "ref": "", "dest": "", "exit_ref": "", "exit_n": 0},
  "then": null,
  "road": {"name": "Queen Street", "ref": "", "limit": 50},
  "say": {"n": 17, "i": 3, "kind": "near", "dist_m": 320},
  "ack": {"req": "k3j9x", "ok": true, "error": ""}
}}
```

    Not navigating: `{"nav":{"seq":..,"on":false}}` (+ `ack`).
    `route`: the id of the route in use (rule G6); 0 while the first is
    worked out. `state` (rule G5). `to`: the destination as asked;
    `est` / `vfo` for a followed estimate, `stale` when that estimate is
    gone (rule G12). `pos`: the position on the route (the nearest point
    of the line ahead of the last one; `hdg` the line's direction there,
    degrees from north) and `off_m`, how far the station is from it;
    `null` without a position or a route. `left_m` / `left_s`: what is
    left of the route from `pos`. `next`: the next step ahead (`i` its
    number in `nav_route.steps`) and the road distance to it; `then`: the
    step after it, in the same form, when it follows within 150 m of
    road, else `null`. `road`: the road the position is on (`limit` =
    its `maxspeed` in km/h, 0 unknown). `say`: rule G14; `null` before
    the first. Distances are metres, times seconds, always; the page
    makes them words.
G5. **States**: `routing` (the first route is being worked out),
    `guiding`, `off_route` (rule G10: a new route is being worked out,
    the old one still shown), `arrived` (rule G11), `no_position` (no
    position for 5 s - a tunnel, no fix: the last route stays), `failed`
    (`why`: rule R1 / R6 / R7's sentence; navigation stays on so the
    page shows it, until `NAV_STOP` or a new `NAV_GO`).
G6. **`nav_route` message**: once for each new route (and in the connect
    sync / `GET_NAV` while there is one):

```json
{"nav_route":{
  "route": 5, "region": "new-zealand", "left": true,
  "dist_m": 15230, "time_s": 960, "end_gap_m": 0,
  "line": [-36861200, 174758100, 150, -220, ...],
  "steps": [{"type": "depart", "mod": "e", "at": 0, "dist_m": 410, "name": "Queen Street",
             "ref": "", "dest": "", "exit_ref": "", "exit_n": 0}, ...]
}}
```

    `line`: the first point as latitude and longitude in 1e-6 degrees,
    then each next point as two differences. The line is thinned (no
    point further than 2 m from it is dropped) and, if the message would
    pass 1 MiB, thinned more; `at` counts the points sent. The route ids
    grow; a page draws the route whose id the last `nav` names.
G7. The connect sync sends `nav`, then `nav_route` when there is one.
G8. An older page ignores both keys. A page offers directions only after
    it has had a `nav` message.
G9. **Progress**: the position on the route moves forward only (a fix
    that lands behind the last one within 30 m is jitter); a step is
    passed when the position is past its point. Under 2 m/s the last
    heading measured above it stays in use, for at most
    `NAV_HDG_KEEP_S` (120 s): one fix of a slow vehicle before a U-turn
    does not put it on the way back.
G10. **Off the route**: more than `NAV_OFF_M` (40 m) from the line at 3
    ticks running with a position newer than 3 s, at a speed over 1 m/s.
    Then a new route from the position and heading (rule R3), not more
    often than every `NAV_REROUTE_MIN_S` (5 s); state `off_route` until
    it is there. If none is found the old route stays and the search is
    tried again after 15 s. A new route is taken up where the vehicle is
    on it by then, however long the search took (looked for from where
    the search began, forward by what can have been driven since).
    **A route that begins away from the vehicle** (its first point more
    than `NAV_OFF_M` from the position it was asked for - a car park, a
    track the map lacks, the water): until the vehicle has been within
    `NAV_OFF_M` of the line it is off the route only when it is
    `NAV_APPROACH_M` (100 m) further from the line than when the route
    was made, and of rule G14 only `start` is said; and while each new
    route again begins away, the next
    search waits twice as long as the last (5, 10, 20 .. up to
    `NAV_REROUTE_MAX_S`, 60 s), 5 s again once the vehicle is on a
    route.
G11. **Arrived**: within 30 m of road of the route's end, or past it.
    A point destination: state `arrived` for 20 s, then navigation ends
    by itself (`on: false`). A followed estimate: `arrived` while it
    holds; the navigation goes on (rule G12).
G12. **A followed estimate**: the destination is the VFO's current
    estimate. A new route when it has moved more than the larger of
    100 m and a tenth of the straight distance from the station to it
    since the route in use was made, not more often than every
    `NAV_EST_MIN_S` (15 s). When the estimate is gone (a reset, DoA off)
    the last one stays the destination, `to.stale` true, until there is
    one again.
G13. A new destination, a new route or a stop never leaves a search
    running: it is cancelled (rule R6) and its result dropped.
G14. **What is said** (`say`): the receiver decides when, the page makes
    the sentence. `n` grows by one with each; a page speaks the `say`
    whose `n` is larger than the last it has seen, and its first `nav`
    message after connecting only sets that mark (nothing old is
    spoken). `i` = the step, `kind`:
    - `start`: once a first route is there - the `depart` step (and the
      first turn when it is within 400 m).
    - `far`: the road distance to the step is at most the speed times
      35 s, kept within 300 .. 2000 m.
    - `near`: at most the speed times 12 s, kept within 80 .. 400 m.
    - `now`: at most the speed times 4 s, kept within 15 .. 80 m.
    - `arrive`: rule G11.
    - `back`: rule G23.
    A step whose stretch of road from the step before is shorter than a
    kind's distance at that moment does not get that kind (a turn 150 m after the last one: `now` only, and
    the step before it carried it as `then`). `dist_m`: the distance at
    that moment. Nothing is said for a new route as such: its steps get
    their kinds as they come due - and the first step ahead on a new
    route gets the kind its distance calls for at once, whatever the
    stretch behind it (a turn 35 m after a re-route is said `now`). The
    `arrive` step gets `far` and
    `near`, never `now`: `arrive` is what is said when rule G11 holds.
G15. Never two `say` in one tick; `back` goes before `now` before `near`
    before `far`; a kind is said once for a step of a route.
G16. During `off_route`, `no_position` and `failed` nothing is said.
G17. Log lines: one to stdout for a start ("navigation: route 15.2 km,
    34 steps, 12 ms"), a re-route, an end; faults to stderr. **Never a
    position, a name or a destination** in a log line.
G18. `nav::start()` / `nav::stop()` in `main()` after `roads::start()`;
    the release hook of rule S15 is set here: the region in use being
    deleted or replaced ends the route ("failed": "The road data was
    removed") or, replaced, routes again. A mapping is never closed
    under a search that still reads it: the search holds it too, and the
    hook returns after its 3 s all the same (where a mapped file cannot
    be replaced - Windows - the replace then fails like any other). A
    replace that failed leaves the region in use with its old file; a
    delete that could not remove the file (the same case) is refused,
    "Can't delete it now - try again", and the region stays.
G19. The assistant, the settings store, the recorder, the web mapper and
    the logs never see a destination or a route.
G20. Constants in `include/config.hpp` with the names used above.
G21. No test hook in the receiver: tests move the station through a
    stand-in gpsd (`KRAKEN_GPSD_HOST` / `KRAKEN_GPSD_PORT`, the location
    source GPS) - the path a real drive takes.
G22. An older receiver never sends `nav`: rule G8 keeps a new page quiet.
G23. **Going the wrong way**: while `guiding`, a station that moves
    faster than 2 m/s in a direction more than `NAV_BACK_DEG` (120
    degrees) from the route's at its position, at 2 new fixes running, has
    `"back": true` in `nav` (the key is absent otherwise) until it no
    longer does, and gets a `say` of kind `back` (`i` the next step,
    `dist_m` 0) - not more often than every `NAV_BACK_MIN_S` (30 s),
    across routes. This is what a route that begins behind the vehicle
    is to the driver (rule R3's U-turn at once after a missed turn; a
    standing start driven off the other way): the router adds no step
    for it.

### Parts 8 and 9 as built (2026-12-20; details in `nav-router.md`)

Where part B's build is more exact than the rules above, this holds:

- **Costs only where there is a choice** (rules R4, R7): a turn's cost and
  a U-turn's cost count where the road offers two or more ways on; a bend
  with one way on costs nothing. A U-turn is made only at a crossing or a
  dead end.
- **Islands** (rule R2): a road piece from which fewer than 64 nodes can
  be reached is passed over for a snap only when another road lies within
  300 m beyond it. The destination's motorway rule looks at the 64
  nearest positions.
- **A second, relaxed search** (rule R5): when the strict search finds no
  path, one more allows restricted roads anywhere at 10 times their time
  (the way out of a pocket that only restricted roads leave). Roads a car
  may not use at all are never in the file, so never in a route.
- **Rule R13's trips** are 20 - 40 km by road.
- **A navigation without a route** (`failed`, rule G5) is tried again
  every 15 s when the road data changed, the station moved 100 m, or the
  destination is a followed estimate; not when the road data was removed.
- **`say`** (rule G14) is `null` in a new navigation until its first
  say; `say.n` goes on growing across navigations (a page never sees one
  number twice while the receiver runs).
- **An `ack`** (rule G1) answers only a command with a usable `req`.
- **A fix's age** (rule G2) is counted from when its time last changed,
  on the steady clock - not against the wall clock (a Pi without network
  time can be hours off).
- **Off route** (rule G10): the three ticks must each bring a new fix.
- **One-lane roads** (`oneway=alternating` / `reversible`, rule I12) are
  driven both ways: New Zealand's state highways have them at bridges (a
  reference router that closes them sends Blenheim - Nelson round by
  545 km instead of 118).

## 10. The page: directions (part C; rules C1 - C24)

The page's NAVIGATION section. Shared state is the receiver's: the page
sends a command and draws from `nav` / `nav_route` - nothing optimistic.

C1. **Where directions start** (each sends `NAV_GO`):

| Place | Control | Destination |
|---|---|---|
| The map's menu (right click, long press) | Directions to here | the point |
| A marker's panel | Directions | the marker, its name |
| The search pin | Directions | the result, its name |
| The DF panel, at the estimate | Directions | the VFO's estimate (followed) |
| Drive mode | Navigate (rule C9) | the estimate or a point picked on the map |

    Shown once the receiver has sent `nav` (rule G8). With no ready
    region (a `roads` message has come and names none; without any
    `roads` message nothing is asked), pressing one asks (`uiConfirm`): "Directions need
    road data." / "Add your region in Offline maps." - button **Open
    Offline maps** (opens the panel at its Road data part and closes
    the map popup that held the control - on a phone it lay over the
    panel).
    A press's answer shows where it was pressed: busy, and the
    receiver's sentence when it refuses. Once it says ok, a map popup
    that held the control (the search pin's, a marker's, the map's
    menu) closes - it would lie over the Directions panel and the
    route; the search pin stays.
C2. **The route on the map**: the line of the route in use (under the DF
    overlays, above the base map), the part behind `pos` dimmer; a dashed
    line from the route's end to the destination when `end_gap_m` is over
    20; the destination's mark; the next step's point marked. Palette
    tokens; readable on a light and a dark base map. Drawn by the map's
    own drawing code from state in the globals block.
C3. **The Directions panel** (the map's top-left column, the Viewshed
    panel's pattern; opens with a route, not in drive mode): the
    destination's name (or "Transmitter estimate", or the position), "12
    km · 14 min", **Stop**, the **Voice** switch, **Units** (km / mi),
    and the steps (icon, sentence without its distance, the stretch's
    length), the next one marked and kept in view. A press on a step
    shows its point on the map. Closing the panel does not stop the
    navigation: a chip "Directions" on the map opens it again. The
    panel keeps its top part and two steps whatever else is open in the
    column: another panel there shrinks first.
C4. **States** in the panel and the turn card, a few words each: `routing`
    "Finding a route…"; `off_route` "Off route - finding a new one…";
    `no_position` "No position"; `arrived` "Arrived"; `failed` the
    receiver's sentence.
C5. **Units**: per browser (`localStorage` `kraken_nav_units`, `km` or
    `mi`); until chosen, `mi` for a browser whose language is `en-US`,
    `en-GB`, `en-LR` or `en-MM`, else `km`. Shown: `km`: under 1 km
    metres rounded to 10 ("320 m"; from 995 m "1.0 km"), else "1.2 km",
    from 10 km whole; `mi`: feet rounded to 50 ("500 ft") until the
    rounded figure reaches 528 ft, then "0.1 mi", "0.3 mi", from 10 mi
    whole. Never a 0: at least "10 m" / "50 ft". Time: "14 min", from an
    hour "1 h 05 min".
C6. **Step sentences** (English; names from the file escaped on screen,
    spoken as they are; a part in braces only when its value is there;
    `<n>th` = 1st, 2nd, 3rd, 4th ...):

| Step | Sentence |
|---|---|
| `depart` | Head `<north / north-east / ...>`{ on `<name>`} |
| `turn` left / right | Turn left{ onto `<name>` / toward `<dest>`} |
| `turn` slight | Bear left{ onto `<name>` / toward `<dest>`} |
| `turn` sharp | Turn sharp left{ onto `<name>` / toward `<dest>`} |
| `turn` uturn | Make a U-turn |
| `continue` | Continue onto `<name>` |
| `keep` | Keep left{ toward `<dest>` / onto `<name>`} |
| `merge` | Merge{ onto `<name>`} |
| `exit` | Take exit `<exit_ref>`{ toward `<dest>`} - without a ref: Take the exit{ toward `<dest>` / onto `<name>`} |
| `roundabout` | At the roundabout, take the `<n>th` exit{ onto `<name>`} |
| `ferry` | Take the ferry |
| `arrive` | You have arrived{ at `<name>`} - with a side: "... It is on the left." - with `end_gap_m` over 50: "... The destination is `<distance>` from the road." |

    A road is named by its `name`, else its `ref`; "toward" wins over
    "onto" where both are there - but not for a `turn`, which is told
    by its road and "toward" only without one. **The same road**: a
    step whose road is the one the step before it had (a fork or a
    roundabout along one road) reads "to stay on `<name>`" in place of
    "onto `<name>`" ("Keep left to stay on Cobham Drive"); the turn
    card's road line reads "Stay on `<name>`" then.
    **The steps list's arrival** reads "Arrive{ at `<name>`}{, on the
    left}" - "You have arrived" is for the moment it is true.
C7. **Spoken** (rule G14's `say`): `far` and `near`: "In `<distance>`,
    `<sentence, lower case first letter>`."; `now` and `start`: the
    sentence, and with a `then` step: "`<sentence>`, then `<its
    sentence>`."; `arrive`: its sentence. Spoken distances: `km`: "300
    metres" (under 1 km, rounded to 50, at least 50), "1.5 kilometres",
    "1 kilometre", "2 kilometres"; `mi`: "500 feet" (rounded to 100, at
    least 100), "a quarter mile" (up to 0.375 mi), "half a mile" (up to
    0.75 mi), then the nearest half mile ("1 mile", "1.5 miles"). `far`
    and `near` for the `arrive` step: "In `<distance>`, you arrive{ at
    `<name>`}." A `continue` step without a name: "Continue".
    **Lists from the map** (rule R14 passes text on as it is, and OSM
    writes several signs' places or numbers as `a;b;c`): the page splits
    `dest`, `ref` and `exit_ref` at `;`, trims each part, drops empty and
    repeated ones. Shown: joined with " / ", a `dest` cut to its first
    three ("Nelson Street / City Centre / Sky City"). Spoken: of a
    `dest` the first two, joined with " and " ("toward Waitakere and
    Helensville"); of a `ref` or `exit_ref` the first only. A `;` is
    never shown or spoken.
    **An arrival not yet reached**: while the `arrive` step is the next
    one (or a say's `then`), the card and the voice say "you arrive at
    `<name>`"; "You have arrived" and the side ("It is on the left")
    belong to the `arrive` say alone.
    **The `then` part is short**: its manoeuvre alone, without "onto"
    or "toward" ("Turn right onto High Street, then turn left"; "...,
    then at the roundabout, take the 3rd exit"; "..., then take the
    ferry") - the road comes when that step is said itself; only "then
    you arrive{ at `<name>`}" keeps its name.
    **A large roundabout**: an `exit_n` above 6 is not shown or said as
    a number when the step has a name, a `ref` or a `dest` - "At the
    roundabout, take the exit onto `<name>`", with a `dest` alone
    "... take the exit toward `<dest>`" (nobody counts nine exits;
    Wellington's Basin Reserve has eleven). A `roundabout` step can be
    the first after `depart`, at the route's first point (a start on
    the ring).
C8. **Voice**: the browser's `speechSynthesis`, an English voice (the
    page's choice: a local one before a network one), rate 1. On per
    browser (`kraken_nav_voice`, on until switched off). While it speaks
    the radio's audio is lowered to a quarter (the audio engine's gain,
    ramped 150 ms) and comes back at the end - also if the browser never
    reports the end (a time limit from the sentence's length). A new
    `say` cuts the one being spoken. No voice on the device: the Voice
    control says "No voice on this device" when pressed.
C9. **Drive mode - buttons**: twelve (two more): **Navigate** and
    **Voice**. Navigate opens a popover of the Layers popover's kind
    (rows 56 px): not navigating - **To the transmitter** (the VFO
    shown; without an estimate the row's second line says "No estimate
    yet" and a press does nothing), **Pick on the map** (the next press
    on the map is the destination; a strip "Press the destination" with
    **Cancel** until then); navigating - **Stop**, **Whole route** (fits
    the map to it; Follow brings the vehicle back), and the two rows
    above to change the destination. Navigate is lit while navigating.
    Voice switches the spoken directions (lit when on; the `speech`
    pictogram - not the speaker, which is Audio's). On a receiver without directions both are
    dimmed and a press says "This receiver has no directions - update
    it" in the strip. In drive mode rule C1's question is not asked: a
    refusal or a `failed` state shows the receiver's sentence.
C10. **Drive mode - the turn card**: while navigating, a card with the
    next step's arrow (by `type` / `mod`, from the icon set: new
    pictograms in its style), the distance to it, the road's name or the
    sentence's short form ("Exit 23B", "2nd exit"), `then` as a small
    second arrow, and a line "12 km · 14 min". The name has a line of its
    own across the card beside the arrow (nothing shares it) and is cut
    with an ellipsis only when it does not fit there. Rule C4's states in its
    place. The bearing readout stays what it is.
C11. **Drive mode - sizes**: at every size of *drive-mode.md*'s table the
    turn card, the bearing card and the twelve buttons are all visible,
    nothing overlaps, targets are at least 56 px and 12 px apart, the
    card's distance is at least 40 px type, and the free map - the share
    of the window no card or button covers - is at least 40 % (portrait
    phone) / 35 % (landscape phone). The
    layout is the part's own; screenshots of every size in Night and Day
    go to the orchestrator before the rest is built on it.
C12. Day / Night: the card, the popover and the strip follow the HUD's
    tokens (`tools/theme_palette.py --check` passes).
C13. **Follow while navigating**: as now (the vehicle in the free part's
    middle); the route needs no fit. "Whole route" turns Follow off.
C14. The map's menu stays off in drive mode; Pick on the map is its own
    one-press mode and ends with the press, Cancel, Esc or leaving drive
    mode.
C15. Every `title` one sentence; every `?` tip at most three; no
    mechanism. Pictograms by `icon()`; no browser dialogs.
C16. Texts from the receiver (names, `why`) are escaped on screen.
C17. The page keeps nothing of a destination (no `localStorage`).
C18. `nav_route` for a route the last `nav` does not name is kept only
    until the `nav` that names it comes (one, the newest).
C19. A press on a start control gives feedback at once (the control
    busy) and the outcome from the receiver's `ack` / state; a refusal's
    sentence is shown where the press was (the strip in drive mode).
C20. Keyboard: every control reachable; Esc closes the popover first,
    then leaves drive mode as now.
C21. Nothing changes for a user who never asks for directions but the
    two buttons in drive mode and the menu item.
C22. No JS error on an older receiver (no `nav`, no `roads`).
C23. The phone layout: the Directions panel is usable at 360 px wide.
C24. *drive-mode.md* (buttons, sizes, the turn card) and *icons.md* are
    brought up to date by part C; its own notes are `nav-page.md`.
C25. **Going the wrong way** (rule G23): while `nav.back` is true the
    turn card shows the U-turn arrow and "Make a U-turn" in place of the
    next step (no distance; the road line stays), in the Directions
    panel too; the `back` say is spoken "Make a U-turn when you can." A
    `say` of a kind the page does not know is never spoken.

## 11. Constants of parts B and C (`include/config.hpp`)

`NAV_TICK_MS` 500, `NAV_SNAP_START_M` 5000, `NAV_SNAP_DEST_M` 25000,
`NAV_OFF_M` 40, `NAV_REROUTE_MIN_S` 5, `NAV_EST_MIN_S` 15,
`NAV_ROUTE_MAX_S` 20 (the strict and the relaxed search together),
`NAV_HDG_KEEP_S` 120, `NAV_APPROACH_M` 100, `NAV_REROUTE_MAX_S` 60,
`NAV_BACK_DEG` 120, `NAV_BACK_MIN_S` 30, `NAV_SEARCH_MAX_NODES` (set from part B's
measurement of memory per node; the figure and its memory said in
`nav-router.md`).

## 12. Position from the phone (part D; rules M1 - M20)

The location source **Phone** - the option that was "Mobile App" (value
`mobile`, `LocationSource::MOBILE`, until now a stub that gave 0, 0): the
station's position is the position of a phone or tablet that has this
page open. The page reads the device's Geolocation and gives it to the
receiver; every other part of the receiver then sees a moving station as
it does with a GPS receiver on gpsd. The wire between the page and the
receiver is part D's own (both ends are its); the rules are what it must
do.

M1. The option's value stays `mobile` (saved settings, the 8081 page and
    the Android app keep working); its label becomes **Phone** (since 2026-12-29
    **Mobile device**, the row **Position source**, was Location; this
    section keeps the name Phone). With
    Phone chosen and no device giving a position the station has no
    position (0, 0, as before).
M2. **One device gives the position** at a time - the *feeder*: the page
    whose user switched **Use this device's position** on. Choosing
    Phone as the location on a device switches it on there (the outcome
    works from the one choice). Switching it on on another device takes
    over; the first one's switch goes off and says who has it ("Another
    device gives the position").
M3. The switch is remembered per browser: a feeder that is loaded again
    (the phone was restarted, the page reopened from the Home Screen)
    feeds again by itself when the browser still allows Geolocation
    without asking; otherwise the switch is off and says "Press to
    allow location".
M4. Geolocation is asked with high accuracy and no cached fixes
    (`watchPosition`). A fix is sent when it comes, not more often than
    twice a second; a device that stands still still shows as alive (the
    last fix again at least every 2 s). The same fix is sent again for at
    most 60 s: after 10 s without a new one the page asks the device for
    a fresh fix (and again each time it stays quiet), and when none comes
    for 60 s the position is lost - a device whose GPS stopped does not
    hold an old position.
M5. **A position counts** for `MOBILE_POS_MAX_AGE_S` (5 s) from its
    arrival, by the receiver's own clock (a phone's clock is not
    trusted); after that the station has no position until the next. A
    fix with an accuracy worse than `MOBILE_POS_MAX_ACC_M` (100 m), or
    with numbers that are not finite or out of range, is not a position.
M6. **Heading** is the fix's course over the ground while its speed is
    at least what the gpsd path asks for a course, and is kept while
    slower - the rule of the GPS source, the same thresholds (read from
    its code, one shared constant if there is none). The phone's compass
    is used only where the user asks for it (M21): in a car it is wrong by
    tens of degrees, and a heading error is a bearing error.
M7. **Every part that follows a moving station follows the phone**: each
    place that tests the location source (mobile DF's collecting and its
    turn pause, the bearing history's station track, the recorder's
    position track, the web mapper, array calibration, incidents, Voice
    to Text's position, the DoA log, the playback's override, the
    assistant's status, the 8081 page) treats Phone as it treats GPS,
    unless it is about gpsd itself. The list of the places found, with
    what each does now, is in `nav-phone-position.md`.
M8. A recording's playback overrides the station's position as before;
    fixes that arrive meanwhile change nothing and are not kept.
M9. Page-only commands (through `ControlHandler::handle_page_message`:
    never from the replay, the assistant, scanners or test
    transmissions), never persisted. A fix is the station's position
    like a GPS fix: it goes where GPS fixes go (the map push, the DoA
    log, the bearing history) and nowhere else - never into
    `doa_settings.json`, never into a log line.
M10. The receiver tells every page who feeds and how fresh and how
    accurate the position is (in the connect sync and on change, not
    more than once a second), so each page can show the state.
M11. **What the user sees** (the Station Information box, under
    Location, when Phone is chosen; a few words each):

| State | Text |
|---|---|
| The switch | Use this device |
| Its tooltip | Sends this phone's or tablet's position and heading to the receiver while this page is open. |
| Feeding | Position ±`<n>` m |
| Feeding, accuracy worse than 100 m | Poor position: ±`<n>` m |
| Waiting for the first fix | Waiting for the position… |
| Another device feeds | Another device gives the position |
| Nobody feeds | No device gives the position |
| The browser refused | Location is blocked for this page |
| No secure context | Needs HTTPS |
| No Geolocation in this browser | This browser has no location |
| Allowed before, must be asked again | Press to allow location |
| The feeder's page is hidden for over 5 s (told on the other pages) | Device position lost |

    The box's `?` tip, its Phone sentence: "Mobile device: a
    phone, tablet or laptop with this page open."
M12. Drive mode on the feeder keeps feeding (the screen stays awake
    there already). In drive mode a lost phone position shows as the
    readout's existing "No station position" reason.
M13. The feeder's page going away (closed, the socket lost) ends its
    feeding at once on the receiver (not after the 5 s): the other pages
    say "No device gives the position".
M14. A fixed (Static) or GPS location source ignores fixes from pages
    and no page asks its device for a position (no permission question
    for a user who never chose Phone).
M15. The permission question is asked only after a press (choosing
    Phone or the switch) - never on page load.
M16. Two pages in one browser (two tabs): the take-over rule holds
    between them too.
M17. **Home Screen**: the page has a web app manifest and the tags iOS
    wants, so "Add to Home Screen" on Android and iOS starts it without
    the browser's bars, in landscape or portrait as held, with the
    station's callsign as its name where the system allows it and an
    icon in the suite's look. Whatever files this needs are served from
    memory or are in every package (the Dockerfile `COPY`,
    `docker/entrypoint.sh` `link_files`, `.dockerignore`,
    `windows/package.sh`) - a route check tests the body (an unknown
    path answers with the page).
M18. An older page on this receiver: Phone gives no position, as before.
    This page on an older receiver: choosing Phone shows "This receiver
    can't take a phone's position - update it".
M19. Nothing of the position, and no permission state, is sent
    anywhere but to this receiver.
M20. Constants in `include/config.hpp` with the names used above.
M21. **What the station takes from the phone** (2026-12-28, asked for by
    the user; under Location, `PHONE_USE:`): **GPS** (the default, M1 -
    M20 unchanged), **GPS + compass** (the compass gives the heading, also
    while driving), **Compass** (the heading alone; the position is the
    typed one, the station stands). **GPS + gyroscope** (2026-12-30): M24.
M22. The compass heading is from true north on the receiver: the phone
    reports magnetic north, the receiver adds the declination where the
    station is. Without a position there is no heading.
M23. A page that feeds keeps its screen awake: a browser gives neither
    the position nor the compass with the screen off.
M24. **GPS + gyroscope**, for a device fixed in a vehicle: the gyroscope
    gives the turns, the GPS course on straight stretches the direction. No
    compass in it. Until the heading is learned, and whenever it is in doubt,
    the station has the GPS course (M6): never less than GPS alone.

## 13. The turned and tilted map (part E; rules V1 - V23)

Drive mode's map as a car navigator shows it: the vehicle's heading
up, the vehicle low on the screen, the ground seen from behind and
above. Page only (`kraken_doa.html`); nothing of the receiver changes.
Its design notes and measurements: `nav-view.md`.

V1. **Three views**, in drive mode only: **North up** (the map as it
    is today), **Heading up** (the map turned so that the vehicle's
    heading points up the screen) and **Tilted** (heading up, and the
    ground seen at `NAV_VIEW_PITCH_DEG` from straight down). Outside
    drive mode the map is north up and flat and none of this runs: no
    listener, no timer, no transform, no extra canvas.
V2. **The control** is one round button on the map, in a corner of the
    free part (rule C11), at least 56 px and 12 px from any other
    target; it does not take a place in the button grid, and rule C11's
    shares still hold with it counted as covering. It shows a compass
    needle that points to north on the screen (straight up in North up)
    and the present view: which end is north, and which of the three
    views is on, can be told at arm's length without reading. A press
    steps North up -> Heading up ->
    Tilted -> North up. Tooltip, one sentence: "Map view: north up,
    heading up or tilted." Its `aria-label` names the view in use
    ("Map view: north up" / "heading up" / "tilted").
V3. **Defaults, kept per browser** (`kraken_drive_view`): one choice for
    while directions are on (`nav.on`), **Tilted** until changed, and
    one for otherwise, **North up** until changed. A press changes the
    choice of the present situation; when directions start or end the
    view becomes that situation's choice. Nothing else is stored.
V4. **Follow holds the view.** Heading up and Tilted exist only while
    Follow is on. A drag of the map turns Follow off as today, and the
    map goes back to north up and flat about the place that was in the
    free part's middle - so with Follow off every gesture and every
    function of the map is exactly today's. Follow on again brings the
    situation's view back. "Whole route" (rule C13) is north up.
    While turned or tilted: a pinch, the wheel, a double-click and the
    + / - buttons zoom about the vehicle; a press for Pick on the map
    (rule C14) takes the place under the finger, exactly (within 2 px
    of what is drawn there).
V5. **The vehicle** stands at the free part's horizontal middle,
    `NAV_VIEW_ANCHOR` of the way down it, in Heading up and Tilted
    (more road ahead than behind); in North up where it is today. In
    the turned views it is drawn as an arrow pointing up, part of the
    HUD (upright, not tilted, not on the turned picture), at least
    32 px, readable on the Day and the Night map (3 : 1 against both).
    The map's own station mark is not drawn a second time under it.
V6. **Whose position and heading.** While directions are on and
    `nav.pos` is given with `off_m` <= 40: `nav.pos` (the place on the
    route and the route's direction there - the map does not swing
    with the GPS course's noise). Otherwise the station's position and
    heading, as Follow uses them today. **Going the wrong way** (rule
    G23, `nav.back`): the place stays `nav.pos`, the heading is the
    station's own (it has none: the route's direction turned round) -
    the road the vehicle drives down runs up the screen and the route
    lies behind it, so the map agrees with the card's "Make a U-turn".
    No heading yet: the last one
    used in this drive-mode session; none ever: north is up until one
    comes (the view chosen stays chosen).
V7. **Smooth.** Between two ticks the picture moves on along the
    heading at the speed of the last ticks, for at most
    `NAV_VIEW_DR_MAX_S` past the last tick, then stands. A new tick is
    met within `NAV_VIEW_EASE_MS` without a jump, unless it is more
    than 50 m from where the picture is (then at once, the heading
    too). The heading alone never jumps: the map turns the short way
    round, at most `NAV_VIEW_TURN_DPS` (a right-angle corner in under a
    second - the route's direction changes by 90 degrees from one tick
    to the next there).
    Frames are drawn only while something moves: standing still costs
    no frames. The camera's frames may be capped (30 a second) where a
    frame costs more than a display frame. `prefers-reduced-motion`: no easing, the picture steps
    from tick to tick.
V8. **One picture.** The base map and everything the page draws on the
    map - tiles, the lobe, bearing lines, the heat map, the estimate
    and its ellipse, markers, the route and its destination, and the
    viewshed, signal and range layers when shown - turn and tilt as
    one: for any place in the free part, where the base map shows it
    and where the page draws it differ by at most 2 CSS px, at every
    bearing, at zooms 10 - 19, at every size of *drive-mode.md*'s
    table. A bearing line still passes through the transmitter's mark;
    the bearing card (up = straight ahead) is untouched.
V9. **Text stays readable.** No label the page draws on the map is
    upside down, mirrored or turned with the map: its baseline is
    level on the screen in every view. In Tilted a label may lie on
    the ground (drawn smaller with distance), and one that would be
    under 9 px high is left out. With a vector base map its own names
    stay upright and sharp (the map library's own turning and
    tilting); a picture base map's names turn with their tiles - that
    is said in `nav-view.md` and nowhere on the page.
V10. **Every base map.** Vector base maps (both of *offline-maps.md*
    section 11's kinds), picture tiles and no base map at all: the
    three views work with each. Outside the turned views the vector
    map's camera is exactly as today (bearing 0, pitch 0, the same
    limits and the same frames).
V11. **No hole, no hard edge.** At every bearing and size the free
    part is covered: no empty corner, no strip of background where map
    should be, nothing cut with a straight edge inside the picture. In
    Tilted the far end - the top `NAV_VIEW_SKY` of the free part -
    fades into the HUD's background colour.
V12. **North up is untouched.** In North up, and after leaving drive
    mode from any view, the map's picture is pixel for pixel the one
    the build before part E draws for the same state, and every input
    does what it did. After leaving drive mode nothing of part E is
    left: no transform in any computed style, the vector map's camera
    at bearing 0 and pitch 0, canvases at their own size.
V13. **Cost** (measured on the phone sizes with a 100,000-point route,
    the heat map on and a vector base map): the page's own script time
    of a moving frame (the base map's redraw apart: 5 - 24 ms here, the
    same in North up) within 8 ms at the median and 16 ms at the worst
    on this machine; the page's map canvases in the turned views hold at
    most `NAV_VIEW_MAX_MP` megapixels together (the pixel ratio is
    lowered there if need be - never the base map's sharpness in North
    up); the page's own layers are drawn again only when their data
    changes or the camera leaves the part already drawn, not at every
    frame; no memory that grows over a 30-minute replayed drive.
V14. **Furniture.** The map's attribution stays on the screen, upright
    and readable, in every view (the licence asks for it). (The page
    has no scale bar.) A graticule's edge labels and the offline areas' labels
    are not drawn in the turned views. A popup that hangs on a place
    of the map closes when the view turns; none stays at a wrong
    place.
V15. **The transmitter fit** of Follow (*drive-mode.md*: the map zooms
    out until the estimate and its label are 60 px inside the free
    part) works in the turned views with what is really seen: 60 px
    inside the free part below the faded far end - while directions are
    off. While directions are on it does not run in the turned views
    (rule V23: the route shows the way, and the fit would zoom out to
    the whole town).
V16. **Changes while turned**: the window resized, the device turned
    over, Day / Night, another base map, the vector map's graphics
    context lost and restored, the page hidden and shown, directions
    starting and ending, the location source changed, a playback
    started - the view stays right or steps back to North up, never a
    torn or frozen picture, never an exception.
V17. No vector map library call outside what `offline-maps.md` section
    11 lists plus the camera's bearing and pitch (and what reading the
    camera needs); the library stays non-interactive; the vendored
    file is not changed.
V18. Day / Night: the button and the arrow use the HUD's tokens
    (`tools/theme_palette.py --check` passes); a new pictogram follows
    `icons.md`.
V19. No request of any kind is added; nothing of a position is stored
    or logged.
V20. **Words**: the button's tooltip and its three labels (rule V2).
    No other new text, no setting in the sidebar.
V21. Constants in one block of the section, each with its reason:
    `NAV_VIEW_PITCH_DEG` 50, `NAV_VIEW_ANCHOR` 0.72, `NAV_VIEW_SKY`
    0.12, `NAV_VIEW_TURN_DPS` 120, `NAV_VIEW_EASE_MS` 400,
    `NAV_VIEW_DR_MAX_S` 1.5, `NAV_VIEW_MAX_MP` 4, `NAV_VIEW_ZOOM` 16,
    `NAV_VIEW_ZOOM_MIN` 15. Part E sets them by
    looking at the result and says why.
V23. **Street zoom.** While directions are on, a turned view that
    begins (directions starting in drive mode, drive mode entered with
    directions on, Follow switched on again, the view stepped on from
    North up) with the map's zoom below `NAV_VIEW_ZOOM_MIN` (15) sets it
    to `NAV_VIEW_ZOOM` (16): a user who starts directions sees streets,
    not the country leaning back. The user's own zooming after that is
    kept until the turned view ends. Without directions the zoom is not
    touched.
V22. **Not in this version**: a zoom that follows the speed, lanes,
    junction pictures, buildings in 3D, terrain, a turned or tilted
    map outside drive mode, turning the map with two fingers.

### Round 2 of the view (rules V24 - V32; 2026-12-21)

The user, after trying it: "in follow mode with the tilted map the lobe,
range rings, and blue routing line become very blurry. If we click and
drag the map it also snaps back into top down non-follow mode. We should
be able to stay in tilted mode by dragging the map around (which just
turns follow mode off). So we probably need a seperate button for
switching between the tilted and top down views."

These rules replace rule V1's "three views", rule V2's one button, rule
V3's stored value and rule V4's first half; everything else stands.

V24. **Turn and tilt are two choices.** *Turn*: **North up** or
    **Heading up**. *Tilt*: **Top down** or **Tilted**
    (`NAV_VIEW_PITCH_DEG`). All four pairs exist. Drive mode only (rule
    V1's last sentence stands).
V25. **Two round buttons** side by side in the free part's bottom left
    corner, each as rule V2 sizes it (at least 56 px, 12 px from any
    other target, rule C11's shares holding with both counted as
    covering, at every size of *drive-mode.md*'s table):
    - the **compass** (rule V2's needle, pointing to north on the
      screen): a press changes the turn. Tooltip: "North up or heading
      up." `aria-label`: "Map turn: north up" / "heading up".
    - the **tilt** button, lit while Tilted (as Follow is lit while
      on), its pictogram a map seen from behind and above. Tooltip:
      "Tilt the map." `aria-label`: "Tilted map: on" / "off".
V26. **Kept per browser** (`kraken_drive_view`):
    `{"nav":{"up":"heading","tilt":true},"free":{"up":"north","tilt":false}}`
    - those are the defaults. The older stored form (`"north"`,
    `"heading"`, `"tilted"` per situation) is read as its pair. A press
    of either button changes the present situation's choice; directions
    starting or ending set that situation's pair (starting also turns
    Follow on, as today - also when a drag had turned it off).
V27. **Follow off keeps the view.** A drag moves the map under the
    finger and turns Follow off - nothing else: the tilt stays, the
    bearing stays what it was at the press, the zoom stays. The ground
    point under the finger at the press stays under it for the whole
    drag (within 2 px, for a press in the free part below the faded far
    end; above it the drag moves the map as if pressed at the fade's
    lower edge). While Follow is off the camera stands, the bearing
    does not turn with the heading, and the wheel and a double-click
    zoom about the pointer's ground point, + / - about the free part's
    middle. A pinch keeps the ground point that was under the fingers'
    middle at its start under their middle as they move (so two
    fingers moving together also pan). Rule V23's street zoom acts
    only with Follow on. Rule V4's Pick on the map holds as it stands.
V28. **The vehicle while Follow is off**: the arrow of rule V5 at the
    vehicle's own place on the map, turned to its heading as the screen
    sees it, moving with the ticks (rule V7's easing); not drawn when
    its place is outside the free part. Frames only while something
    moves.
V29. **Follow on again** (the Follow button): the camera goes back to
    the vehicle with the situation's pair, by rule V7 (over 50 m away:
    at once).
V30. **The buttons with Follow off** change the picture about the free
    part's middle (the ground point there stays there), store the
    choice and leave Follow off. Heading up chosen then: the bearing
    becomes the vehicle's heading of that moment and stands.
    **Whole route** (rule C13): Follow off, the route fitted, north up
    and top down for that look only - nothing stored, both buttons
    showing it; Follow on brings the situation's pair back. A press of
    either button during that look stores the pair it gives.
V31. **North up + Top down** is the untouched map of rule V12, Follow
    on or off: no plane, no transform, no extra canvas. Every other
    pair runs on the camera. North up + Tilted with Follow on: the
    vehicle at the free part's middle (not the anchor: ahead is not
    up), the arrow turned to its heading.
V32. **Sharp at any tilt.** In every view on the camera, the line work
    the page draws on the map - the route and its casing, the range
    rings, the lobe's outline and fill, bearing lines, the vehicle's
    track, the estimate's ellipse and marks, the markers' shapes - is
    drawn at the screen's own resolution through the camera, not as a
    stretched picture. Measured on a screenshot at the device's pixel
    ratio: across such a line's edge the step from 10 % to 90 % of its
    contrast takes at most 1.5 device pixels more than the same edge in
    North up + Top down, anywhere in the free part below the faded far
    end. A line's width follows the ground's scale at its place (it
    narrows with distance as the roads do), never under its own width
    or 1 CSS px, whichever is less. A see-through wide line (a route's
    casing) is one filled outline on the ground: no darker patches
    where its pieces meet. What may stay a stretched picture: picture
    tiles (rule V10), colour fields that are soft by nature (the heat
    map; the viewshed, signal and range layers) and pictures (icons) -
    these lie under the sharp line work. Rule V8 (within 2 px of the
    base map), rule V9 (text) and rule V13 (cost, measured again with the 100,000-point
    route, the rings and the lobe on the screen) hold for it. Where
    two things overlap, what lies on top in North up lies on top here -
    exceptions are listed in *nav-view.md* with their reason.
