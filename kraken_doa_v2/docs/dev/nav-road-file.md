# The road file and its importer

Part A1 of offline navigation (`navigation.md` rules I1 - I16, F1 - F9):

- `kraken_doa --roads-import` turns an OSM extract (`.osm.pbf`) into a road file.
- `roads::RoadFile` (`include/roads_file.hpp`) reads that file in place for the router.

| File | What |
|---|---|
| `src/osm_pbf.cpp`, `include/osm_pbf.hpp` | the PBF reader: streaming, every length checked, zlib only |
| `src/roads_import.cpp`, `include/roads_import.hpp` | the importer (`roads_import_main`, called first thing in `main()`) |
| `src/roads_file.cpp`, `include/roads_file.hpp` | the reader; the header is its API document (units, failures, threads) |
| `src/roads_preamble.cpp`, `include/roads_preamble.hpp` | the 256-byte preamble (shared; not A1's) |
| `tools/roads_check.cpp` | invariants, dump, nearest against brute force, search timings, damaged-file queries |

## 1. The layout, byte by byte

The file is little-endian throughout (rule F1). Every field is read with
explicit byte loads, so no struct is ever copied from memory.

| At | Bytes | What |
|---|---|---|
| 0 | 256 | the preamble (rule F2) |
| 256 | 4 | u32 `0x54534B52` (`RKST`) |
| 260 | 4 | u32 16: the number of table entries |
| 264 | 16 x 24 | per section: u64 offset, u64 bytes, u64 count (records) |
| 648 | 4 | u32 CRC-32 (zlib) of bytes 256 - 647 |
| 652 | 4 | 0 |
| 656 | ... | the sections, each starting at a multiple of 8, in the order below |

Sections 13 - 15 are spare (0, 0, 0). A later version may add sections there.
A reader of this version ignores them.

| # | Section | Record | What |
|---|---|---|---|
| 0 | NODE_POS | 8: i32 lat, i32 lon (1e-7 degrees) | graph nodes in Hilbert order |
| 1 | NODE_FLAGS | 1 | `NodeFlag` bits |
| 2 | NODE_INC | 4, nodes + 1 entries | the first INC entry of each node; the last entry = 2 x pieces |
| 3 | INC | 4: piece x 2 + side | the pieces at each node. side 0: the node is the piece's `a` |
| 4 | PIECES | 16: u32 a, u32 b, u32 length_cm, u32 attr \| dirs << 30 | dirs bit 0 = a->b allowed, bit 1 = b->a |
| 5 | SHAPE_OFF | 4, pieces + 1 entries | the first SHAPE byte of each piece |
| 6 | SHAPE | bytes | inner points only, from a towards b: zigzag varint (dlat, dlon) from the point before (a's position first) |
| 7 | ATTRS | 20: u8 class, u8 maxspeed (255 unknown), u16 flags, u32 name, ref, destination, destination_ref | deduplicated |
| 8 | STR_OFF | 4, strings + 1 entries | string i = STR[off[i], off[i+1]) |
| 9 | STR | bytes | strings sorted bytewise; string 0 is "" |
| 10 | JUNCTIONS | 12: u32 node, u32 ref, u32 name | sorted by node |
| 11 | RESTR | 16: u32 node, u32 from_edge, u32 to_edge, u32 type \| only << 8 | sorted by node, from, to |
| 12 | RTREE | 16: i32 min_lat, min_lon, max_lat, max_lon | leaves (16 pieces each, in piece order) first, then each level up to the root |

The counts in the section table follow from each other, and `open()` checks
every one:

- NODE_FLAGS has nodes entries and NODE_INC has nodes + 1.
- INC has 2 x pieces entries and SHAPE_OFF has pieces + 1.
- STR_OFF has strings + 1 entries, and strings - 1 = the preamble's `names`.
- The R-tree's level sizes come from pieces alone.

**Edges.** An edge id is piece x 2 + dir: dir 0 runs from a to b, dir 1 from b to a.

- **Twin in O(1):** `twin(e) = e ^ 1`.
- **Identity:** the piece is the identity both directions share (rule F7).
- **No edge table:** a one-way piece has only one of its two edge ids in use (`edge_exists`).
- **One list for both:** a node's INC entries give its outgoing and its
  incoming edges from the same list. Entry p x 2 + side means: outgoing =
  p x 2 + side, incoming = p x 2 + (side ^ 1), each when its direction bit
  is set.
- **Loops:** a piece that runs from a node back to itself has both of its
  entries at that node.

**Each shape is stored once.** A piece's shape runs from a to b. The reverse
direction reads the same bytes backwards (`edge_shape`). The end points are
the nodes' own positions, so they are not stored again.

**Order.**

- **Nodes:** by a Hilbert curve of order 32 over (lon + 180°, lat + 90°) in 1e-7°.
- **Pieces:** by (lower node, upper node, the importer's way order). A piece
  therefore sits near its nodes in the file, and so does its shape.
- **Measured locality (F5):** a 30 km search over New Zealand brings in
  0.1 - 6.1 MB of the 61 MB mapping, and the whole country 25.6 MB (section 5).

**Nearest road (exact, no pass at open).** The R-tree is packed: leaves are
runs of 16 consecutive pieces. Each piece's box holds its whole shape.

- **Across 180°:** a piece whose shape crosses 180° gets a box spanning every
  longitude.
- **Search:** best-first, by a lower bound to each box in the query's
  tangent plane. The longitude gap is wrapped, so a box just across 180° is near.
- **Order of results:** sorted by distance, then by piece id. They are the
  true k nearest by the reader's own distance, not "the nearest in the same cell".
- **Damaged files:** a work budget (4 x the R-tree's boxes + 64 steps)
  stops the search; the call then returns -1.

**The preamble's box** (rule F2). Latitudes are the roads' minimum and
maximum. Longitudes form the narrowest stretch that holds every road;
`min lon > max lon` means it crosses 180° and runs from `min lon` east to
`max lon`.

- **Fiji:** 176.9140960 .. -178.4984595.
- **New Zealand:** 167.1506027 .. -176.1632985 (with the Chathams). That
  is the westernmost road point; the extract's own bounds reach further west.

How it is computed:

1. **Each piece gives one stretch:** its shape unwrapped from node a, each
   step the short way round, so a piece's nodes and the straight segments
   between them are all inside the box.
2. **The stretches are external-sorted** (S_lon, 8 bytes per piece).
3. **Two sweeps run round the circle.** The first finds how far the last
   stretches reach past +180°. The second meets every empty stretch once,
   the one across ±180° first.
4. **The longest empty stretch is the box's outside.**

Edge cases:

- **A tie:** the box that does not cross 180° wins. The stretch across
  ±180° is met first, so ties go to it.
- **A box that would end at -180°** is written as ending at +180° (not crossing).
- **One node, or all nodes on one meridian:** min = max (+180° counts as -180°).
- **No empty stretch at all:** -180 .. 180.

The reader does not use the preamble's box. The R-tree has its own boxes,
and a piece that crosses 180° gets every longitude there.

`roads_check` checks the box another way: it splits stretches at ±180°,
merges them and measures the gaps. It confirms:

- every node and shape point is inside;
- the width is 360° less the longest gap;
- the box crosses 180° only if no gap of that length touches 180°.

**Distance.** For a query, the reader uses the plane tangent at the query
point. Metres are measured with the WGS84 radii of curvature there:
meridional M, and N cos(lat) east-west. Each shape segment is straight in
degrees, unwrapped relative to the piece's first point.

**Measured error.**

| Check | Result |
|---|---|
| Distance against Vincenty, Fiji, 300 points (88 by 180°) | worst 0.0043 % |
| Snap point from its piece | 0.1 mm at most |
| `along_m` | 2.2 mm at most |
| Chosen piece against the true nearest | 4.5 cm at most (ties of a few cm are resolved by the plane metric) |

**Lengths.** Vincenty's inverse formula on WGS84 is used per segment (the
public `RoadFile::segment_m`). It falls back to a mean-radius haversine for
nearly antipodal points, which no road has. The segments of a piece are
summed and rounded once to centimetres. `roads_check` recomputes every piece
and allows ±1 cm. The error is the error of Vincenty's formula (below 1 mm).
Shapes are straight segments between OSM points, as drawn.

**Names.** `str()` ids:

- **Ids:** 1 .. strings - 1, given in byte order after deduplication.
- **Cleaning:** each string is cut at its first NUL, then to 255 bytes at a
  UTF-8 character boundary.
- **Count:** the preamble's `names` = strings - 1. String 0 ("") is not counted.

## 2. The passes

Every list larger than a constant goes through `Sorter`, an external sort.

**Records.** A record is a byte string compared with memcmp. Keys are
big-endian, so every record has one total order.

**In RAM.** Records grow from the front of an arena, and 16-byte index
entries grow from its back: u64 key prefix, u32 offset, u32 length.

**On disk.** When the arena is full, it is sorted and written as one run
(`kroads-<pid>-<n>` under `--tmp`). A run is a sequence of records, each
prefixed with its length as a varint. Runs are merged with a heap, in
several passes when there are more runs than the fan-in (4 - 64, from the memory).

**Same answer either way (rule I7).** The same order comes out whether a
sorter stayed in RAM or spilled. Nothing downstream depends on which.

**The memory budget.**

- The pool is `--mem-mb` - 32 MiB. The 32 MiB hold the blob being decoded
  (up to 32 MiB raw) and the program.
- Each sorter asks for a share of the pool limit.
- A sorter that has finished but is still held in RAM gives back what it
  does not use. If a later sorter needs room, the held one is "parked":
  written out as a single run.
- A sorter being read is pinned, so it is never parked mid-read.

**The work space bound (rule I8).** The files under `--tmp` may hold at
most `ROADS_IMPORT_TMP_FACTOR` (16) x the extract's size + 256 MiB. Every
write to a work file asks for room first; past the bound the import ends
with exit 2, "Not a usable OpenStreetMap extract - get it from Geofabrik."
(the bytes in the `error` line's detail), and its files are removed. A real
extract needs 1.24 x (New Zealand at 64 MiB) to 2.04 x (Fiji at 64 MiB)
its size; the 256 MiB covers small extracts. Hostile extracts that
compress far better than OSM data (identical ways, millions of identical
relations) meet the bound. The constant lives in `roads_import.cpp`
(`config.hpp` is not the importer's file).

**Delta sums wrap.** Ids, refs, member ids and dense coordinates are
delta-coded; their sums are taken modulo 2^64 (`wrap_add`), so a hostile
delta gives a wrong id (dropped later as missing) or a position out of
range (refused), never undefined behaviour.

**Passes over the extract.**

1. **Index.** The importer reads every blob header: the type, the position
   and the data size. Nothing is decompressed. A cut file ends here with exit 2.
2. **Scan** (stage `scan`). Ways and relations are read in blob order. A
   road way that passes rules I10 - I13 gives:
   - one S_ref record per node reference (node key, way, position);
   - its tags;
   - its strings.

   A restriction relation of I15 gives S_rel and S_rmem.
   - **Fast path:** the header says `Sort.Type_then_ID`. A bisection over
     the blob index finds the first blob that holds ways or relations, and
     the scan starts there.
   - **Slow path:** otherwise the scan starts at blob 0.
3. **Nodes** (stage `nodes`). The ids of the road nodes go into a Bloom
   filter: k = 5, about 24 bits per id, at most a quarter of the pool. Then
   every node blob is read, and a node that passes the filter gives an
   S_node record (position, I14 flags, junction ref / name).
   - The filter only thins the records. The exact join comes in B1, so
     false positives do not change the file.
   - On the fast path, the scan reads only the node blobs before the
     bisection point.
4. **Build** (stage `build`): twelve merge steps, B1 - B12 in the code.

   | Step | What |
   |---|---|
   | B1 | the join S_ref x S_node gives the way points with positions; the refs of missing nodes are dropped (the way is cut there) and counted: more dropped than found is exit 2 (rule I9) |
   | B2 | strings sorted: STR, STR_OFF, owner -> id |
   | B3 | restriction members: way id -> way index |
   | B4 | each way cut into pieces at graph nodes; ends keyed by Hilbert value; driving-side evidence |
   | B5 | ATTRS deduplicated |
   | B6 | graph nodes numbered in Hilbert order: NODE_POS, NODE_FLAGS, NODE_INC, junctions |
   | B7 | pieces in final order |
   | B8 | PIECES, SHAPE_OFF, SHAPE, R-tree leaves, lengths, latitudes of the box, km; S_lon (each piece's stretch of longitude) -> the box's longitudes (`lon_box`) |
   | B9 | INC |
   | B10 | restrictions: members' pieces at the via node -> RESTR, NODE_FLAGS patched |
   | B11 | JUNCTIONS |
   | B12 | R-tree upper levels |

   Each step's output is a section file under `--tmp`, or a sorter that the
   next step reads.
5. **Write** (stage `write`).
   1. The sections are laid out and the table and its CRC computed.
   2. `<out>.tmp` is written: the preamble, the table, then each section
      copied from its temp file.
   3. The file is synced, and the temp files are removed.
   4. A stop is checked one last time.
   5. `fs_replace` renames the file to `<out>`, and the folder is synced.

**When the file says it is sorted but is not.** The fast path needs blobs in
the order nodes, then ways, then relations. Two cases are caught:

- A node blob before the bisection point holds a way or a relation.
- The scan from the bisection point finds no way at all.

Either one throws `NeedSlowPath`. The importer then removes its temp files,
gives the Bloom filter's share of the pool back, and starts again on the
slow path (the same pool peak and sorter runs as an extract without the
sort flag: Fiji with a way blob moved, `mk_false_sort.py`). Progress does
not go backwards: the store just sees `scan` held longer.

**What makes a graph node** (rule F8):

- a way's first and last node;
- a node used two or more times, by any ways or twice by one way;
- a node with any I14 flag;
- the via node of every restriction relation the scan keeps (a forced mark
  in S_ref), also one that B10 leaves out later (rule I15 (a) - (c)): the
  pieces do not depend on B10's decisions.

**Barriers.** A blocking barrier (NODE_BARRIER) becomes one graph node per
piece end that meets it, so roads do not connect through it. Each copy has
one piece and the barrier's position.

**Ways.**

- A reference to a node the extract does not hold cuts the way there (I9).
  The node is then not part of any piece. A border cut drops a few; if
  more road references are missing than found (forced via marks not
  counted), the extract is not usable: exit 2, "This extract lacks most of
  its roads' positions." New Zealand and Fiji miss none (6,593,174 and
  697,782 found).
- An extract made with locations on ways (`LocationsOnWays` among the
  header's required or optional features) has no separate node positions:
  exit 2 at the header, "This extract has no separate node positions - use
  a plain .osm.pbf."
- The same node twice in a row counts once.
- A way with more than 2000 references (the OSM API's limit) is skipped and
  counted (`long_ways`).
- A way with fewer than 2 references gives no piece.
- A closed way (a ring) is one piece from its first node back to itself,
  unless other nodes on it are graph nodes.
- Two ways between the same two nodes stay two pieces.

**Turn restrictions without OSM ids in the graph.**

- **Scan:** each restriction member is kept as an OSM way id.
- **B3:** maps each way id to the importer's way index, through the sorted
  list of road way ids.
- **B4:** streams each way's member records (S_rw, sorted by way) beside
  the way's points. A member way must END at the via node (rule I15 (a)):
  the via is its first or last reference, and it meets the via nowhere
  else. The one exception: a one-way way (`oneway`, `-1`, a roundabout,
  a motorway) that passes the via exactly once, and is not also the other
  member (the same way in both roles goes to S_rbad). It gives both piece
  ends at the via, and B10's direction filter keeps exactly one: the edge
  arriving for `from`, the edge leaving for `to`. Any other member that
  passes the via sends the relation to S_rbad (`member_not_ending_at_via`).
  A member that ends at the via writes, for its piece end there, the
  (relation, role, piece, side, way, angle) record. A member way that does
  not meet the via at all goes to S_rbad as `member_not_at_via`.
- **The angle** (rule I15 (b), only used for `no_u_turn`): the direction
  from the via into the member way, measured over its first 15 m
  (`TURN_MEASURE_M`, the router's R9 length) or to the end of the way's
  run of points if it is shorter. The point 15 m along is interpolated
  linearly in 1e-7 degrees; the direction is atan2(dlon x cos(lat), dlat)
  in millidegrees. A first segment bent by a mapping detail of a metre or
  two does not decide it.
- **B10:** merges three streams by relation: S_rel (each scanned
  relation), S_rr (the member ends with their pieces), S_rbad. Per relation:
  - **from** gives the edges that arrive at the via node;
  - **to** gives the edges that leave it.

  Then, in this order (rule I15; each left-out relation is counted in
  `done`'s `"restr_skipped"`, and with `KRAKEN_ROADS_STATS=1` named in a
  `stat restr_skipped <osm id> <reason>` line):
  1. in S_rbad as `member_not_ending_at_via`: left out (a);
  2. members not all found, or no edge in the allowed direction, or from,
     via and to not at one node: skipped as before - counted as
     `member_not_at_via` if one of its member ways does not meet the via
     (a relation whose other members still give a from and a to edge is
     kept: the stray member is ignored, as before);
  3. more than 32 (from, to) pairs (`MAX_RESTR_PAIRS`): left out,
     `over_32_pairs` (c);
  4. `no_u_turn` whose from and to are different ways: the turn is
     to.angle - (from.angle + 180°), normalised to (-180°, 180°]. If any
     pair turns by less than 90° it is not a U-turn: left out,
     `no_u_turn_under_90_degrees` (b). Exactly 90° is kept.
     `only_u_turn` is not measured.

  The relation becomes one RESTR entry per (from, to) pair, with these
  exceptions:
  - A u-turn on one way (from = to, which can only be at a dead end now)
    keeps only the turns back along the same piece.
  - Any other kind never names the turn back along the same piece.
- **Over 64 members:** left out at the scan and counted,
  `over_64_members` (its stat line is printed at the scan).
- **Streamed, not held (rule I6):** no per-relation or per-node list is
  kept in memory. S_rel carries the OSM id (24-byte records), S_way the
  way's reference count (22 bytes) so B4 can tell an end from a middle.
  The RESTR write patches NODE_FLAGS in place as the entries stream by.
  The sorters a step is done with (S_rw after B4, S_rend and S_tp before
  the merge) drop their runs at once. The relation count is checked
  against 2^32 - 1.
- **The file holds no OSM ids at all.**

**Left out in New Zealand and Fiji** (`"restr_skipped"`, the extracts of
2026-12). New Zealand: 5,241 kept, 9 left out; against the importer
before rule I15 (a) - (c) the dump differs in exactly the two Sartors Ave
restrictions and their via nodes' RESTRICTIONS flag. Relation 19528729
(no_left_turn from London Street onto one-way Glasgow Street, the via its
middle node) is kept by the one-way exception.

| Relation | Reason | What |
|---|---|---|
| 15048873 | no_u_turn under 90° | Sartors Ave: the two ways meet at a shallow angle; the nodes are driven through both ways now |
| 15048874 | no_u_turn under 90° | the same junction, the other way round |
| 7720291, 12350817, 12372087, 16534624, 16534625, 17622101, 17830793 | member not at via | a from or to way that does not meet the via node, and no other member of that role does; skipped before too, now counted |

No relation has more than 64 members. Fiji: none (7 kept, 1 via way
skipped).

**Via ways are not kept.** The layout has no record for a path of several
edges. Such relations are counted in `done`'s `"via_way_skipped"`: 383 of
New Zealand's 5,366 restriction relations, 7 %. Rule I15 allows this. A
later format version could add a section of edge sequences.

**`--threads`.** The option is checked (1 - 256), and the file is the same
whatever its value (I7, tested with 4). The importer runs one thread in this
version: the sorts are I/O- and memory-bound at the Pi's budget, and the
measured stages are inflate and parse bound (section 5). A later version can
inflate blobs on several threads without a format change.

**`--stop-with-parent`** (no value; the store always passes it): a thread
watches `getppid()` every 250 ms and, once the process that started the
importer has ended, stops it as SIGTERM would (exit 5, `error Stopped.`, its
files under `--tmp` removed). Measured within 0.6 s. Windows: no watch; the
receiver's job object (KILL_ON_JOB_CLOSE) ends the importer hard and the next
start removes `tmp-<id>/` (`nav-road-store.md`).

**Where the F4 checks are.**

- **`open()`, O(1):**
  - the preamble (F3);
  - the table: its magic, count and CRC;
  - each section's bounds and record size;
  - the counts against each other and against the preamble;
  - the first and last entries of NODE_INC, SHAPE_OFF and STR_OFF;
  - the R-tree's size derived from the piece count.
- **At use** (the "middles" of the CSR arrays):
  - **Ids:** every node, piece, edge, attr and string id is bounds-checked
    against its count.
  - **CSR ranges:** each range taken from NODE_INC, SHAPE_OFF or STR_OFF
    must be increasing and inside its section.
  - **Pieces:** each piece's a and b must be below nodes and its attr below
    attrs.
  - **Shapes:** a piece's SHAPE range over `SHAPE_MAX_BYTES` (1,998 inner
    points x 10 bytes) fails before anything is allocated; the decode stops
    at `SHAPE_MAX_POINTS` (2,000, the importer's limit per way) and the
    reserve is capped there too. Varints are at most 5 bytes, decoding
    stays inside the piece's range, and a coordinate past ±90 / ±180 fails
    the call.
  - **Strings:** a STR_OFF range over 255 bytes (`STR_MAX_BYTES`) gives "".
  - **Lists:** a node's INC range (`out_edges`, `in_edges`), its
    junctions and its restrictions are capped at `NODE_MAX_LIST` (4096; New
    Zealand's largest are 11 piece ends and 8 restrictions at a node).
  - **No size from the file is trusted for an allocation:** every
    `reserve` or loop bound that comes from a count or an offset in the file
    is one of the bounds above or a section size checked at `open()`.
  - **R-tree:** the walk counts its work.
- **A failed call** returns false, -1 or "". The router treats the node as a dead end.

## 3. Tag rules as built ("why did it not route there?")

The access value is taken from the most specific of `motorcar`,
`motor_vehicle`, `vehicle` and `access`, in that order. The first one
present wins.

| Rule | Tags | Result |
|---|---|---|
| I10 | `highway` = motorway, trunk, primary, secondary, tertiary (+ `_link` each), unclassified, residential, living_street, service, road, track | a road of that class (links: their road's class + LINK) |
| I10 | `highway` = anything else (footway, path, cycleway, pedestrian, steps, bridleway, corridor, platform, construction, proposed, raceway, bus_guideway, escape, bus_stop, services, ...) | not a road |
| I10 | `route=ferry` with an access value present and not a "no" value of I11 | a road of class FERRY + flag FERRY; without an access value: not a road |
| I10 | `area=yes` | not a road (`area=no` is a road) |
| I11 | access value no, agricultural, forestry, military, emergency, bus, psv | not a road |
| I11 | access value private, destination, customers, delivery, permit, residents | RESTRICTED |
| I11 | `highway=service` + `service` = driveway or parking_aisle | RESTRICTED |
| I11 | any other access value (yes, permissive, designated, unknown words) | open |
| I12 | `oneway` = yes, true, 1 / -1, reverse / no, false, 0, reversible, alternating | forward / backward / both |
| I12 | no or unreadable `oneway`: motorway, motorway_link, `junction` = roundabout or circular | forward |
| I12 | no or unreadable `oneway`: anything else (trunk too) | both |
| I13 | `maxspeed` = n; n mph; n.n; walk; none | km/h rounded (mph x 1.609344); 7; 0 + SPEED_NONE |
| I13 | `maxspeed` anything else (NZ:urban, 50;60, signals), 0, over 254 | unknown (-1) |
| I13 | `junction` = roundabout or circular | ROUNDABOUT (only `roundabout` counts for the driving side) |
| I13 | `toll=yes`; `tunnel` and `bridge` present and not `no` | TOLL; TUNNEL; BRIDGE |
| I13 | `surface` in the unpaved list (unpaved, compacted, fine_gravel, gravel, rock, pebblestone, ground, dirt, earth, grass, grass_paver, mud, sand, woodchips, snow, ice, salt, clay, shells) | UNPAVED |
| I13 | `surface` not a known paved value and `tracktype` = grade2 - grade5 | UNPAVED (a paved `surface` wins over `tracktype`) |
| I13 | `name`, `ref`; on links only `destination`, `destination:ref` | strings (at most 255 bytes, cut at a character) |
| I14 | `barrier` = bollard, block, jersey_barrier, chain, debris, log, cycle_barrier, turnstile, stile, kissing_gate, sump_buster, bus_trap, planter, unless the node's access value is yes, designated or permissive | BARRIER: roads do not connect through it |
| I14 | `barrier` = gate or lift_gate: access value no or private / anything else | BARRIER / GATE (passable) |
| I14 | other barriers (cattle_grid, toll_booth, ...) | nothing |
| I14 | `highway` = traffic_signals, stop, give_way, mini_roundabout | SIGNALS, STOP, GIVE_WAY, MINI_ROUNDABOUT |
| I14 | `highway=motorway_junction` | JUNCTION + `ref` / `name` (`node_exit`) |
| I15 | `type=restriction`; the value from `restriction:motorcar`, else `restriction:motor_vehicle`, else `restriction` | no_ / only_ + left_turn, right_turn, straight_on, u_turn; no_entry, no_exit |
| I15 | `except` naming motorcar or motor_vehicle; `day_on` / `hour_on`; only `restriction:conditional` or `restriction:hgv`; another value | skipped |
| I15 | exactly one via node, at least one from and one to way, all present as roads, at most 64 members, each member way ending at the via (or passing it once as a one-way way, not both members), at most 32 (from, to) pairs, a `no_u_turn` between two ways turning 90° or more | kept; a via way: skipped and counted (`via_way_skipped`); another member way through the via, a member away from the via leaving no from or to edge, more than 64 members, more pairs, a `no_u_turn` under 90°: left out and counted (`restr_skipped`) |
| I16 | one-way `junction=roundabout` rings (direction applied), signed area | more clockwise than counter-clockwise = left-hand; a tie or none = right-hand |

The tag values in this table are compared exactly, case and all.
"Present" means the tag is there and its value is not empty.

## 4. The tests

The tests live in the job's scratch folder (`tmp/nav/a1/`), not in the repo.
`roads_check` is the committed part. Every output file starts with the
commit hash.

| Test | What | Shown to fail by |
|---|---|---|
| `t_tags.py` | I10 - I16: a keep and a drop case for every table line (248 checks), through `roads_check --dump` | 20 mutants of the tag code (`mutants.py`), all caught |
| `t_shapes.py` | F8 shapes, plus I9 with 10 orders and header flags: sorted, unsorted, shuffled, relations first, mixed blocks, a false sort flag; one file, plain or dense nodes, raw blobs | at first it failed on a doubled node and on a false sort flag (fixed); 2 mutants |
| `t_i1.sh` | the real `kraken_doa` under strace: no socket, thread, chdir or settings file; I2 nice 19 and I/O class idle | |
| `t_progress.py` | I3: every stage shown in order, never falling, gaps of at least 0.25 s, `progress write 100` before `done` | it failed (a short write stage was not shown); fixed |
| `t_big.sh` | I6, I7, test 11: Fiji and New Zealand at several budgets, peak RSS, folder peak, byte compare, `--threads 4`, `roads_check` | |
| `t_fuzz.py` | I8 under ASan + UBSan and an RSS bound: 48 crafted cases, 300 cuts, 3,000 outer and 3,000 inner mutations | |
| `t_stop.py` | I5: SIGTERM in each stage (20), kill -9 in each stage, RLIMIT_FSIZE | |
| `t_readfuzz.py` | F3 / F4: 5,000 changed road files (most with their CRCs fixed) and 200 cuts, `roads_check --queries` under ASan + UBSan, the file against a PROT_NONE page | a reader without its section-bounds check: 195 of 5,202 files caught |
| `roads_check --nearest` | nearest() against brute force over every piece, 2,000 points x (k 1, k 8), radii 200 m - 20 km | |
| `t_box.py` | the preamble's box: 15 named cases (crossing, ±180, a ring round the world, one node, ties) and 500 random node sets against a brute force written in the test | the importer before the fix: 280 of 515 |
| `t_snap.py` | the distance itself, against an independent Vincenty + ternary search | a 0.4 % error in the metric: 102 of 300 caught |
| `roads_check --search` | F5: the mapping's pages for a 30 km search (cold and warm), and the whole country | |

**The review round** (`tmp/nav/g/`, on c0ecfc88; each test was run on the
importer and reader before it, 7ce69c43, and failed there):

| Test | What | Before / after |
|---|---|---|
| `t_restr.py` | I15 (a): via at both ends, in the middle of from / to / both, a closed way at and away from the via, a way meeting the via twice, from = to at a dead end and passing through (two-way, one-way), `no_` and `only_` of each, exact R lines; (b): `no_u_turn` at 0, 45, 89, 91, 135, 180° both sides, a bent first 2 m (80° true / 110° first, 100° / 70°), a U-turn across a median; (c): 4 x 8, 3 x 11, 31 x 32, 32 x 32 (65 members), 3,000 relations of 32 pairs | 67 of 121 checks failed / 0 |
| `t_i9.py` | `LocationsOnWays` required and optional; 0, 10, 49, 50, 51, 100 % of the road nodes missing | 4 of 16 / 0 |
| `t_present.py` | an empty value is no tag: `motorcar=""` + `access=no`, `tunnel=""`, `bridge=""`, a ferry with `motorcar=""`, a bollard with `motorcar=""` + `access=yes`, `restriction:motorcar=""`, `day_on=""` | 8 of 11 / 0 |
| relations, 16 M | the review's 16 M identical relations at 64 MiB; 8 M and 16 M real ones with random ids (`gen_rels.py`) | 8 M: 156 MB RSS / 37 MB; 16 M kept at 32 MB RSS, 1.77 GB temp, 71 s; the identical 16 M meet the temp bound (exit 2, 31 MB, 4 s) |
| temp bound | the review's 8 x 8 pair relation; 16,000 identical 2000-node ways (`gen_ways.py`, 109 KB) | both past 1 GB (stopped) / pair8: 1 left out, 1 s; ways: exit 2 at 257 MB, nothing left |
| zlib past raw_size | a stored-block stream that inflates 16 bytes past raw_size after 150 KB of empty blocks (`mk_inflate_over.py`), ASan | stack-use-after-scope in zlib's memcpy / exit 2 |
| false sort flag | Fiji with a way blob moved before the nodes, at 64 MiB, against the same blobs without the sort flag | pool peak 1 MiB higher (the Bloom share never given back) / equal, file equal (I7) |
| `probe` | the review's `nz_shapeoff` and `shape512m` (sparse) under `ulimit -v 1500000` and ASan; an offset fuzz: every u32 of NODE_INC, INC, SHAPE_OFF, STR_OFF and RESTR set to 0, to 0xFFFFFFFF, one past its section and swapped with the next, each reader call after each (14.8 M changes on New Zealand, 0.86 M on Fiji, ASan + UBSan); a node with 4,097 piece ends | 5.2 M points, bad_alloc, shapes over 2,000 points / every call bounded, 0 FAIL |
| `p6` | the review's delta-sum overflows under UBSan, `-fno-sanitize-recover=all` | 3 runtime errors / none |
| `mut_g.py` | one mutant per new check (15) | all caught |

The earlier suites on c0ecfc88: `t_tags.py` and `t_shapes.py` each needed
one change for rule I15 (a) - a `no_u_turn` from a way back onto itself
through the via, and the order test's restrictions at grid crossings the
ways pass through, are now left out (the order test moved its relations to
the crossings where ways end). `t_box.py`, `t_fuzz.py` and `t_readfuzz.py`
unchanged and clean.

## 5. Measurements

The machine: x86_64, 16 threads, 31 GB, NVMe. The release build is `-O3`.
The figures come from `t_big.sh` on commit 5385815b (raw output:
`tmp/nav/a1/out/big.txt`, with `KRAKEN_ROADS_STATS=1` lines).

| Extract | --mem-mb | Total s | scan | nodes | build | write | Peak RSS | Temp peak | Sorters spilled |
|---|---|---|---|---|---|---|---|---|---|
| Fiji 17 MB | 2048 | 1.04 | 0.12 | 0.31 | 0.34 | 0.27 | 84 MB | 4.7 MB | 0 |
| Fiji | 64 | 1.05 | 0.13 | 0.33 | 0.35 | 0.24 | 33 MB | 35 MB | 3 |
| New Zealand 408 MB | 2048 | 12.1 | 2.02 | 6.44 | 3.55 | 0.08 | 720 MB | 61 MB | 0 |
| New Zealand | 512 | 14.7 | 2.23 | 8.23 | 3.99 | 0.25 | 331 MB | 382 MB | 3 |
| New Zealand | 128 | 17.2 | 2.36 | 9.70 | 5.00 | 0.19 | 90 MB | 495 MB | 13 |
| New Zealand | 64 | 13.6 | 2.54 | 6.76 | 4.08 | 0.20 | 39 MB | 498 MB | 15 |

How to read the table:

- **Stage times** include the progress lines' pacing: a stage change waits
  out the rest of 0.25 s (rule I3), up to about 0.75 s per import. That is
  most of Fiji's time; the import itself took 0.6 s before the pacing.
- **Stage shares (New Zealand, 2048):** scan 17 %, nodes 53 %, build 29 %,
  write 1 %. The nodes stage inflates and parses about 7 M nodes per
  second (56.7 M in New Zealand): zlib and varints.
- **Times vary** by about ±20 % between runs on this machine. For example,
  New Zealand at 64 took 12.5 s and at 128 took 15.4 s in an earlier run.
- **Temp peak** is the importer's own count of its files under `--tmp`.

**After the review round** (c0ecfc88, `tmp/nav/g/out/big.txt`; New
Zealand at 64 MiB, three runs each, interleaved, the machine's load 8 - 10
from other jobs):

| Importer | Wall s | Peak RSS | Temp peak |
|---|---|---|---|
| before (7ce69c43) | 14.1, 16.2, 21.2 | 39.3, 38.9, 39.1 MB | 506,716,799 |
| after | 16.5, 14.6, 14.9 | 39.1, 39.3, 39.2 MB | 506,567,019 |

The temp factor (temp peak / extract): New Zealand 1.24, Fiji 2.01; the
bound is 16 x + 256 MiB (6.8 GB and 545 MB). New Zealand at 64 against
4096, and `--threads 1` against 4: the same bytes but 24 - 31 and 124 - 127.

**Disk space.** The most the import holds on disk at once, besides the
extract, is the larger of:

- the temp peak;
- twice the road file (at the write, the section files and `<out>.tmp`
  exist together).

An outside sampler of the output's folder (every 0.1 s) agrees: 498 MB at
64, and 122 MB at 2048 when it caught the write.

For `ROADS_SPACE_FACTOR` (the extract plus that peak, over the extract):

| Extract | at 64 / 128 MiB | at 512 | at 2048 |
|---|---|---|---|
| New Zealand | 2.22 | 1.94 | 1.30 |
| Fiji | 3.01 (35 MB, covered by the 512 MiB reserve) | | |

I propose 2.5. Peak RSS stays under `--mem-mb` + 64 MiB in every run. At
2048 the pool is not filled: New Zealand needs about 0.7 GB to stay in RAM.

**The road file (New Zealand).** 61,114,656 bytes:

- 821,949 nodes, 930,403 pieces, 1,754,989 edges, 185,151 km;
- 55,061 names, 5,241 restrictions (relations kept; 9 left out by rule
  I15, 383 via ways), 90,307 attribute records.

Sections, MB:

| Section | MB |
|---|---|
| node_pos | 6.58 |
| node_flags | 0.82 |
| node_inc | 3.29 |
| inc | 7.44 |
| pieces | 14.89 |
| shape_off | 3.72 |
| shape | 20.50 |
| attrs | 1.81 |
| str_off | 0.22 |
| str | 0.77 |
| junctions | 0.004 |
| restr | 0.08 |
| rtree | 0.99 |

**Against the trial (F9).** The trial's reader made 56 MB; this file is
61 MB, 9 % more. The difference comes from what the trial did not have:

- the R-tree (1.0 MB), so nearest needs no pass at open;
- SHAPE_OFF (3.7 MB), so a shape is found in O(1);
- more graph nodes: 821,949 against 745,675. The extra ones are I14-flagged
  nodes, restriction via nodes and barrier copies;
- more pieces: 930,403 against 857,810, since each new node cuts a way.

The shapes, 20.5 MB, are smaller than the trial's 24.

**Possible saving.** INC (7.4 MB) could be halved: the a-side of each piece
is already contiguous in piece order. That would change the layout, so it is
left for a format version 2.

**Search (F5, `roads_check --search`, New Zealand; `out/search_nz.txt`).** Each start had its
page cache dropped first (`posix_fadvise DONTNEED`).

| Search | Pages brought in | Cold | Warm |
|---|---|---|---|
| 30 km, 20 random starts (555 - 185,847 nodes settled) | 0.10 - 6.05 MB | 1.3 - 166 ms | 0.3 - 23 ms |
| Whole country (806,763 nodes) | 25.6 MB | 536 ms | 91 ms |

**Nearest** (`out/nearest_nz.txt`, `out/nearest_fiji.txt`). Every query matched the brute force exactly:

| File | Queries | Mismatches |
|---|---|---|
| New Zealand | 4,000 | 0 |
| Fiji (across 180°) | 4,000 | 0 |

## 6. Not done, not verified

- **Not verified:**
  - speed on a Pi;
  - Windows and macOS: the code is under `_WIN32` / `__APPLE__`, but it was
    not compiled with MinGW or zig in this job (no tools here);
  - extracts over 408 MB;
  - a receiver decoding beside a running import (the I2 priority is set
    and was checked; the effect was not measured);
  - a real ENOSPC: RLIMIT_FSIZE stood in for it and gives the same exit 4.
- **Via-way restrictions** are skipped (counted). Conditional restrictions
  are skipped.
- **One thread**, whatever `--threads`.
- **The blob index** takes 13 bytes per blob from the pool. At `--mem-mb`
  64 it stops at about 322,000 blobs: exit 1, "too large for the memory
  given". Extracts have about 19,000 blobs per GB (New Zealand: 7,686 for
  408 MB), so 64 MiB covers about 17 GB of extract and the store's minimum
  of 128 MiB about 50 GB.
- **The work space bound is a backstop, not a measure:** an extract that
  needs more than 16 x its size in work files is refused even if the disk
  has room. No real extract came near (2.01 x at most).
- **A node with more than 4096 piece ends or restrictions** reads as a
  dead end (no real node has more than 11).
- **Every import that succeeds takes at least 1.0 s.** That is rule I3's
  pacing, not work: `Progress` shows every stage and keeps 250 ms between
  lines, and a tiny extract has five lines (`scan`, `nodes`, `build`,
  `write`, `write 100`), so four waits of 250 ms. Removing the waits needs
  a decision in the contract: fewer lines for a fast import, or bursts
  above 4 a second.
