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
| E Heading-up map | *map.md* | the page's map code |

Parts B - E are outlined in section 8; their contract sections are written
before their work starts.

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

Not in this version: a route across two regions (a route lies within one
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
    [--mem-mb <n>] [--tmp <dir>] [--threads <n>]`. `main()` tests
    `argv[1]` for this before anything else of the receiver runs: no
    settings file read or written, no socket, no receiver thread, no
    chdir. Defaults: `--mem-mb 512`, `--tmp` = the folder of `<out file>`,
    `--threads 1`, `--name` = "".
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
    refused (exit 1).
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
    refused by name ("compressed with lzma: not supported").
I9. Any order of nodes, ways and relations is accepted (an extract sorted
    the usual way - `Sort.Type_then_ID`, nodes then ways then relations -
    is the fast path). A way naming a node the extract does not hold is
    cut there (extracts are cut at their border).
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
| 40 | 16 | 4 x i32 bounding box of the roads kept: min lat, min lon, max lat, max lon, 1e-7 degrees |
| 56 | 8 | u64 nodes of the road graph |
| 64 | 8 | u64 directed edges |
| 72 | 8 | u64 total road length, metres |
| 80 | 8 | u64 names (distinct strings) |
| 88 | 8 | u64 turn restrictions kept |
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
    grows with it (the whole of a country opens at once).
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
    A1's layout should not be larger; its real figures go in
    `nav-road-file.md`.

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
    loop thread but handing over.
S5. An upload that ends early (the tab closed, the network) removes its
    `<id>.upload`; the region's row goes.
S6. **Room**: an upload is taken only if the drive's free space is at
    least `Content-Length` x `ROADS_SPACE_FACTOR` + `ROADS_FREE_RESERVE`
    (512 MiB). The factor covers the extract, the importer's files on
    disk and the road file; it starts at 2.0 and is set from A1's
    measurement of the on-disk path's peak.
S7. An upload of an id that is `ready`: allowed; the old road file stays
    in use until the new one is ready, then is replaced in one step
    (`fs_replace`). If the new one fails, the old one stays.
S8. The importer is started through `kproc` (its own executable, rule I1,
    with `--name <id>`, `--mem-mb` = a quarter of the machine's RAM kept
    within 128 .. 2048, `--tmp roads/tmp-<id>`, `--threads 1`); its
    stdout is read for rules I3 / I4. Exit 0 and a preamble that passes
    rule F3: `<id>.kroads.part` becomes `<id>.kroads`, the extract and
    `tmp-<id>/` are deleted, state `ready`. Any other exit: everything of
    that attempt is deleted, the extract too, state `failed` with the
    importer's `error` sentence (none given: "Preparing failed"). A test
    may name a stand-in importer with the environment variable
    `KRAKEN_ROADS_IMPORTER` (a path; same arguments).
S9. **A stop in the middle** (the receiver stopped, the power went): the
    extract is still there, so the next start compiles it again from the
    beginning. `<id>.try` counts the starts of a compile (written before
    the importer starts, removed when it ends, however it ends); a start
    that finds the count at 2 does not try a third time: the extract is
    deleted and the region is `failed` with "Preparing stopped twice - add
    the file again". Leftovers (`*.upload`, `*.part`, `*.tmp`, `tmp-*/`
    without a compile running) are removed at start.
S10. A `failed` region is a row until it is deleted or the receiver
    restarts (it is not kept on disk).
S11. Files put into `roads/` by hand: a `<id>.kroads` that passes rule F3
    is a `ready` region (one that does not: `failed` with rule F3's
    sentence, and Delete removes the file); a `<id>.osm.pbf` is queued as
    if uploaded. Seen at start and at every `GET_ROADS`.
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
    100 when `ready`; 0 otherwise. `stage`: `scan` / `nodes` / `build` /
    `write` while `preparing`, else `""`. `bytes`: the road file's size
    (`ready`), the extract's (`uploading`: its full length; `queued`,
    `preparing`), 0 (`failed`). `osm_date`: `YYYY-MM-DD` (UTC) of the
    extract's data time, `""` when not said or not ready. `bbox` in
    degrees (min lat, min lon, max lat, max lon), `km` the total road
    length: `ready` only, else `[]` and 0. `why`: a sentence for the user
    (`failed` only). `ack` only in the broadcast that answers a command;
    a page acts only on its own `req`. `seq` grows with every broadcast.
    All text is plain text: the page escapes it.
S13. **Commands**, page-only like `OFFMAP_*` (through
    `ControlHandler::handle_page_message`; never from the replay, the
    assistant, scanners or test transmissions; never persisted; allowed
    during a playback - road data is not signal data):
    `ROADS_DEL:{"req":"<1-32 of [A-Za-z0-9]>","id":"<id>"}` removes the
    region in any state: an upload is cut (its request is answered 409),
    a compile is stopped (the importer is told to stop, then killed after
    3 s), every file of the id is deleted. `GET_ROADS` (a query command,
    from anyone): look at the folder again, broadcast the state.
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

## 6. The page: the Road data part (rules P1 - P9)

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
| A ready row | `<name>` · `<size>` · roads of `<osm_date>` (no date: without the last part) |
| Uploading | Uploading `<pct>` % |
| Waiting | Waiting |
| Preparing | Preparing `<pct>` % |
| Failed | Failed: `<why>` |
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
    receiver's (`uploading` `pct`), so every open page shows it.
P4. **Cancel** of this page's own upload aborts the request and sends
    `ROADS_DEL`; of anything else just `ROADS_DEL`.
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

## 7. Limits and constants (`include/config.hpp`)

`ROADS_FORMAT_VERSION` 1 (in `include/roads_preamble.hpp`, with the
preamble code every part shares: `roads::preamble_encode` / `_decode` /
`_read`), `ROADS_MAX_REGIONS`
16, `ROADS_FREE_RESERVE` 512 MiB, `ROADS_SPACE_FACTOR` 2.0,
`ROADS_IMPORT_MEM_MIN_MB` 128, `ROADS_IMPORT_MEM_MAX_MB` 2048.

## 8. Parts B - E (outline; their contracts are written before they start)

- **B Router and guidance** (receiver): a search over the road file with
  no preprocessing (measured on New Zealand with a reference
  implementation, plain Dijkstra, i7-11800H: 20 - 40 km trips 10 ms
  median, 20 ms worst; the whole country 27 - 116 ms), turn restrictions
  and restricted roads obeyed, off the uWS loop thread, cancellable. The
  route as a line and a list of manoeuvres (turn, keep, roundabout with
  its exit number, motorway exit with its number, arrive). Guidance: the
  position (`StationInfo`) matched to the route, the next manoeuvre and
  the distances pushed at 2 Hz as `{"nav":{...}}`, a new route when off
  the route, arrival; a destination that follows the mobile-DF estimate
  (re-routed when the estimate has moved enough, not more often than a
  set time). Commands `NAV_*`, page-only, never persisted (decision 8).
- **C The page**: "Directions to here" (the map's menu, a marker, the
  search pin, the estimated transmitter), the route on the map, a
  Directions panel; drive mode: a turn card, Navigate and Voice buttons;
  voice by the browser's `speechSynthesis` from templates (the receiver
  sends structure, the page makes the sentence: units, language), the
  radio's audio lowered while it speaks.
- **D Position from the phone**: the location source "Mobile App"
  (`LocationSource::MOBILE`, a stub today) fed by the page's Geolocation;
  a web app manifest so the page starts from the Home Screen.
- **E Heading-up map** in drive mode (the page's projection gets a
  rotation; MapLibre's bearing follows it), then a tilted view.
