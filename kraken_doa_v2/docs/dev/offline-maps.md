# Offline maps (saved map areas, MBTiles files)

Parts of the map kept in the receiver, so the map works in the field without
internet. Started 2026-12-16. Sections 1 - 6 are the contract between the
receiver (`src/offline_maps.cpp`) and the page (`kraken_doa.html`,
"OFFLINE MAPS" section); change them only together with both sides. Sections
7 and 8 are each side's design notes and test history.

## 1. What it is, and what it may not do

- A **set** is one raster map layer kept in the receiver: one MBTiles 1.3
  file `offline_maps/<set id>.mbtiles` (cwd-relative, like every runtime
  file). There are two kinds:
  - **managed**: made by the receiver from tiles the page saved. It has
    **areas**: rectangles of tiles down to a chosen zoom.
  - **file**: an MBTiles file the user made elsewhere (QGIS "Generate XYZ
    tiles (MBTiles)", `gdal_translate -of MBTILES`, tileserver-gl, ...) and
    put into `offline_maps/` (copied there, or uploaded from the page). Read
    only; raster formats only (png / jpg / webp); a vector file (`pbf`) is
    listed as not usable.
- **The browser fetches, the receiver only stores.** kraken_doa never asks a
  map source for a tile and never sees a provider's key: the page fetches each
  tile from the source (CORS `fetch`) and posts the bytes to the receiver.
  The rule in `kraken_doa_v2/CLAUDE.md` ("tiles are fetched by the browser,
  never by kraken_doa") stays true.
- **Only sources whose terms allow it** (researched 2026-12-16 from the
  providers' own pages; quotes in section 6). Saving a view is offered for:
  a Custom source (the user's own tile server, or one whose terms the user
  has checked), USGS The National Map, Sentinel-2 cloudless 2016 (EOX), LINZ
  Basemaps. It is **not offered** for OpenStreetMap's tile server, Esri,
  Mapbox, Google, Azure, MapTiler, Thunderforest, Stadia and HERE: their
  terms forbid bulk download, storing on a server, or even the button
  (OpenStreetMap: "Offline use is not permitted on tile.openstreetmap.org
  ... Any 'download for offline' button ... prohibited"). The page says so
  and names what works instead. Never add a download path for those
  sources, and no "keep what I looked at" store for them either, without a
  new look at their terms.
- A saved set is shown to every browser that opens this receiver, whatever
  map provider that browser has set up: its own layers plus the saved sets.
- Playback (`playback::active()`) does not touch this feature: map tiles are
  not signal data, nothing here is sent out, and the store is not the
  settings store.
- Not in this version: terrain tiles for the viewshed offline, vector tiles,
  refreshing a saved area (delete it and save it again), an assistant tool.

## 2. Tiles, sets, areas

- Tiles are addressed as the page addresses them: XYZ `z/x/y`, Web Mercator,
  `0 <= z <= 22`, `0 <= x, y < 2^z`. The MBTiles file stores
  `tile_row = 2^z - 1 - y` (the spec's TMS flip); nothing outside
  `offline_maps.cpp` sees a flipped row.
- **Set id**: `[a-z0-9][a-z0-9._-]{0,47}`. A managed set's id is given by the
  page: `<provider id>.<layer key>` for a built-in source (`usgs.topo`), and
  `custom.<8 lower-case hex digits>` for a Custom source (the first 8 hex
  digits of SHA-256 of the URL template as typed, trimmed). A file set's id
  is its file stem, lower-cased, every character outside `[a-z0-9._-]`
  replaced by `-`, cut to 48; a file whose id collides with another set's is
  listed as not usable ("same name as another file"): the set already
  known keeps the id (else the managed file, else the first file name in
  byte order), and the other's `id` in the state is `<id>~<n>` (n from 2;
  `~` is outside the pattern, so it never equals a real id), which
  `OFFMAP_DEL` takes to delete that file.
- **Area** (managed sets): an integer tile rectangle at its deepest zoom plus
  every level above it down to `zmin`:
  `{z, zmin, x0, y0, x1, y1}` with `0 <= zmin <= z <= 22`, `y0 <= y1`,
  all inclusive, at zoom `z`. `x0 > x1` means the area crosses the
  antimeridian (columns `x0 .. 2^z-1` and `0 .. x1`); such an area must be at
  most half the world wide (`2^z - x0 + x1 + 1 <= 2^z / 2`), a wider one is
  sent as `x0 = 0, x1 = 2^z - 1`.
- **Coverage** (the one rule both sides use; integers only, so they cannot
  disagree): with `k = z - L` for a level `zmin <= L <= z`,
  `X0 = x0 >> k, X1 = x1 >> k, Y0 = y0 >> k, Y1 = y1 >> k`; tile `(L, x, y)`
  is in the area iff `Y0 <= y <= Y1` and (`X0 <= X1` ? `X0 <= x <= X1`
  : `x >= X0 || x <= X1`). The area's tile count is the sum over the levels.
  A tile deeper than `z` is *under* the area iff its ancestor at `z` is in
  it (shift its x and y right by `L - z`).
- A file set has no stored areas; the receiver reports one synthetic area
  (id 0) from the file's `bounds` / `minzoom` / `maxzoom` metadata (from the
  `tiles` table where the metadata is missing), so the page has one coverage
  rule.
- Limits (constants in `include/config.hpp`, sent to the page in the state):
  `OFFMAP_MAX_AREA_TILES` 100000 per area, `OFFMAP_MAX_TILE_BYTES` 2 MiB,
  `OFFMAP_FREE_RESERVE` 512 MiB kept free on the drive, `OFFMAP_MAX_SETS` 64,
  `OFFMAP_MAX_AREAS` 200 per set.
- A tile is stored once per set; areas of one set share it. Deleting an area
  deletes the tiles no other area of the set covers; deleting the last area
  deletes the file.
- "The source has no tile here" (HTTP 404 / 204 / 410 at the source) is
  stored as a mark, not as a tile: it counts as done, the receiver answers
  404 for it, and it is kept in a table of its own
  (`kraken_none(zoom_level, tile_column, tile_row)`) so the `tiles` table
  stays what other MBTiles readers expect.
- A managed file is an ordinary MBTiles file (QGIS opens it): tables
  `metadata` and `tiles` (+ the unique index) as in the spec, metadata
  `name`, `format` (the first stored tile's; `png` until then), `minzoom`,
  `maxzoom`, `bounds`, `attribution`, `type` = `baselayer`, plus our own
  keys `kraken_offmap` = `1` (what makes a set managed), `kraken_light`,
  `kraken_bg`, and our own tables `kraken_areas`, `kraken_none`.
  A file set may carry `kraken_light` (`0` / `1`) and `kraken_bg` too.

## 3. State broadcast

`{"offline_maps":{...}}` on the control topic: in the connect sync, after
every change, at most once a second while tiles arrive, and in answer to
`GET_OFFMAP` (which also looks at the folder again).

```json
{"offline_maps":{
  "seq": 12,
  "sets": [
    {"id": "usgs.topo", "name": "USGS The National Map · Topo",
     "attr": "USGS The National Map", "file": "usgs.topo.mbtiles",
     "managed": true, "usable": true, "why": "",
     "fmt": "png", "min": 2, "max": 15, "light": true, "bg": "",
     "tiles": 5321, "bytes": 81234567,
     "areas": [
       {"id": 3, "name": "Boulder", "z": 15, "zmin": 2,
        "x0": 6815, "y0": 12420, "x1": 6850, "y1": 12447,
        "total": 1389, "done": 1389, "active": false,
        "created_ms": 1797400000000}
     ]}
  ],
  "free_bytes": 20123456789,
  "max_area_tiles": 100000, "max_tile_bytes": 2097152,
  "ack": {"req": "k3j9x", "ok": true, "set": "usgs.topo", "area": 3, "error": ""}
}}
```

- `sets` sorted by `name` (ASCII case folded), then `id`; `areas` by
  `created_ms`. `bytes` = the file's size (with its journal while open),
  `tiles` = stored tiles (no-tile marks not counted). `min` / `max` = the
  zooms the set holds (they follow the areas; `set.max` of `OFFMAP_ADD` is
  checked, 0 - 22, and not stored). `light` = a light map (the
  page draws rings dark), `bg` = `#rrggbb` under the tiles or `""`.
- `usable: false` + `why` (a sentence for the user) for a file that cannot
  be shown: not an MBTiles file, vector tiles, a colliding name. Such a set
  has no areas.
- `total` / `done`: the area's tile count and how many of them the set
  holds (tiles + no-tile marks). `done == total` = complete.
- `active`: a page is saving this area right now (a `missing` request or a
  stored tile for it in the last 15 s).
- `ack` is present only in the broadcast that answers a command (section 4);
  `req` is the command's own. Every page receives it; a page acts only on
  its own `req`.
- All names and `attr` / `why` are plain text: the page escapes them. Text
  from a file set's metadata is third-party text (cut to 200 characters,
  control characters removed by the receiver).
- Older pages ignore the key; a newer page on an older receiver never
  receives it and shows no Offline maps tool (the page offers the tool only
  after the first `offline_maps` message).

## 4. Commands

Text commands `PREFIX:<json>`. `OFFMAP_ADD` / `_DEL` / `_RENAME` are
**page-only** (taken through `ControlHandler::handle_page_message` only:
not from the settings replay, the assistant, scanners or test
transmissions), never persisted, never replayed, and allowed during a
playback. Each is answered by a state broadcast with `ack` (a refusal:
`ok: false` and `error` = a sentence for the user; nothing changed).

- `OFFMAP_ADD:{"req":"<1-32 of [A-Za-z0-9]>","set":{"id":"..","name":"..","attr":"..","max":15,"light":true,"bg":""},"area":{"name":"..","z":15,"zmin":2,"x0":..,"y0":..,"x1":..,"y1":..}}`
  makes the set's file if there is none (metadata from `set`; an existing
  managed set keeps its metadata, only `maxzoom` / `minzoom` / `bounds`
  follow its areas) and adds the area; `ack.area` = its id. Refused: a bad
  id / rectangle / name, a file set (read only), more than the limits,
  less free space than the reserve, an identical area (same six numbers)
  in the set.
- `OFFMAP_DEL:{"req":"..","set":"..","area":3}` deletes the area and the
  tiles only it covers. Without `area`: deletes the whole set, managed or
  file (the page asks first, naming the file).
- `OFFMAP_RENAME:{"req":"..","set":"..","area":3,"name":".."}`.
- `GET_OFFMAP` (a query command, from anyone): look at the folder again,
  broadcast the state.
- Names: trimmed, control characters removed, 1 - 60 characters.

## 5. HTTP

Every route is behind `request_allowed()` (Host allow-list, Origin = Host)
and needs the `X-Kraken-Token` header when an API token is set (so the page
loads saved tiles with `fetch`, not with `<img>`). Every answer carries
`X-Content-Type-Options: nosniff`. No store work on the uWS loop thread.

- `GET /maptiles/<set>/<z>/<x>/<y>` -> 200, `Content-Type` from the stored
  bytes' own signature (`image/png`, `image/jpeg`, `image/webp` - never
  anything else, whatever was stored), `Cache-Control: private, max-age=300`.
  404: no such set, tile or a no-tile mark. 400: a malformed path.
- `POST /maptiles/<set>/<z>/<x>/<y>?area=<id>` with the tile's bytes as the
  body (`Content-Length` required) -> 204 once it is stored (committed).
  `&none=1` with an empty body stores the no-tile mark. Storing a tile that
  is already there replaces it. Refused: 400 malformed, 403 the set is a
  file set, 404 no such set / area, 409 the tile is not in that area, 411
  no length, 413 larger than `max_tile_bytes`, 415 not a PNG / JPEG / WebP
  by its signature, 507 less free space than the reserve, 503 busy (try
  again).
- `GET /maptiles_missing/<set>?area=<id>&max=<1..2000>&who=<1-32 of [A-Za-z0-9]>`
  -> `{"total":T,"done":D,"missing":[[z,x,y],...]}`: the area's tiles the
  set does not hold yet, lowest zoom first (then y, then x), at most `max`.
  `who` names the page that is saving (required: 400 without); while another `who` was active on
  the area in the last 15 s: 409 (one page saves an area at a time).
- `POST /maptiles_upload/<name>.mbtiles` (the raw file as the body, a
  length required): stored under a temporary name in `offline_maps/`,
  checked (an SQLite file with `metadata` and `tiles`, a raster `format`),
  then moved into place. 200 with the set's id as text. Refused: 400 a bad
  name, 409 a file of that name exists, 411, 415 not an MBTiles raster
  file (the reason as text), 507 not enough free space (the file's length
  plus the reserve).

Fine rules (as built; the page relies on them):
1. A path with a `%`, or z / x / y with a sign or a leading zero: 400.
   `?area=0` is "no such area" (404); a file set is never written (POST:
   403) and has no `missing` (404).
2. POST: 413 comes from `Content-Length` alone, before the body; `none=1`
   with a body, or an empty body without it: 400.
3. Every answer of these routes also carries `Content-Security-Policy:
   default-src 'none'; sandbox`; all but a 200 tile `Cache-Control:
   no-store`; a 503 `Retry-After: 1`. Error bodies are plain-text sentences.
4. An upload's name: `<stem>.mbtiles`, the stem of `[A-Za-z0-9 ._()-]`
   starting with a letter or digit, at most 100 characters (URL-decoded
   first).
5. A command that cannot be read (bad JSON, bad `req`) is answered with
   `ack.req = ""`, `ok: false`. `GET_OFFMAP` answers without `ack`. `seq`
   grows with every broadcast.
6. A file set's synthetic area: `done = total`, `created_ms` = the file's
   time; `light` is true only with metadata `kraken_light` = `1`. A set
   that is not usable has `fmt` `""` and no areas.
7. A no-tile mark stored where a tile is replaces it, and the other way
   round; `done` counts a tile once.

A file set is somebody else's SQLite file: opened read-only, with
`trusted_schema` off and SQLite's defensive mode on, a limit on the time a
query may take and on a blob's length, and only the two spec tables read
(`tiles` may be a view - common in MBTiles files - which is why the limits
matter).

## 6. The page

**Where**: Layers -> Tools -> **Offline maps** opens a panel in the map's
top-left column (the Viewshed panel's pattern: fold, close cross). It holds:

1. **Save this view** - for the base map shown, if its source allows it:
   a name, the detail (the deepest zoom to save: from the view's own zoom to
   the layer's deepest; each choice shows its tile count and an estimated
   size), Save. Every level above the view's zoom down to zoom 2 is saved
   with it (few tiles; the map then works zoomed out). The rectangle is the
   view: each of its edges in normalised Web Mercator times `2^z`, floored;
   rows clamped; columns wrapped; a view at least a world wide, or one
   across the antimeridian wider than half the world, is every column.
   More than the limit: Save is off and the count says why.
   If the source does not allow it: one sentence saying so, and in its `?`
   tip why and what works instead (the sources that allow it, an MBTiles
   file).
2. **Progress** of the area this page is saving: "1,234 of 5,000 tiles",
   Pause / Resume, Cancel (stops; the area stays as it is and can be resumed
   or deleted). The page must stay open: say so where it is seen. The
   saving goes on while the panel is closed, in drive mode and with the map
   hidden.
3. **Saved** - the sets and their areas: name, zooms, tiles, size, date;
   an incomplete area shows "n of m" and Resume (on a page whose shown
   layer is that set's source; elsewhere it says which source to switch
   to); Show (fits the view to it), Rename, Delete (`uiConfirm`). A file
   set: name, zooms, size, Delete. A file that is not usable: its `why`.
   While the panel is open the areas' outlines are drawn on the map with
   their names.
4. Used / free space, and **Add file** (an MBTiles upload with progress;
   the tip says what an MBTiles file is and names QGIS and GDAL).

**Saving** (the page's engine): ask `maptiles_missing` for a batch, fetch
each tile from the source (`fetch`, CORS mode, no credentials), post it to
the receiver, ask again until nothing is missing. At most 2 requests to the
source at a time and never faster than the source's pace (below). A tile's
answer: 200 with an image -> stored; 404 / 204 / 410 -> the no-tile mark;
401 / 403 -> stop ("the source refuses the key"); 429 / 5xx / a network
error -> wait (the `Retry-After` header, else 2 s doubling to 60 s) and try
again, and after 5 failures in a row pause with the reason; a CORS failure
on the first tiles -> stop ("this tile server does not let a page read its
tiles (CORS)"). From the receiver: 507 -> stop (no space), 401 -> the token
prompt, 503 -> wait and retry, 409 on `missing` -> "another page is saving
this area".

**Which sources** (`offline` on a provider in `MAP_PROVIDERS`; absent = not
allowed, with the provider's reason):

| Source | Allowed | Pace | Area limit | Basis |
|---|---|---|---|---|
| `custom` | yes - the tip says: your own tile server, or a source whose terms allow saving its tiles | 2 at a time | the receiver's | the user's own |
| `usgs` (new: Topo, Imagery; USA) | yes | 2 at a time | the receiver's | "Map services and data downloaded from The National Map are free and in the public domain. There are no restrictions" (usgs.gov FAQ) |
| `eox` (new: Sentinel-2 cloudless 2016; world, ~10 m) | yes | 2 at a time, 100 ms between starts | 20000 | CC BY 4.0, "Accept that a Fair Use Policy applies ... spread out your requests rather than sending large batches all at once" (cloudless.eox.at FAQ). Only the 2016 layer: later years are non-commercial |
| `linz` (new: Aerial, Topographic; New Zealand; key) | yes | 2 at a time, 200 ms between starts (their limit: 1,000 tiles / minute) | 50000 (their limit: 1,000,000 tiles / month) | CC BY 4.0; "Standard Access allows limited use of Basemaps APIs without registration. Current limits are 1,000 tiles / minute and 1,000,000 tiles / month." (LINZ Basemaps terms of use) |
| `osm` | no | | | "Offline use is not permitted on tile.openstreetmap.org." (OSMF tile usage policy); Esri: "YOU MAY NOT systematically harvest basemap tiles" |
| `mapbox`, `google`, `azure`, `maptiler`, `here` | no | | | their terms forbid bulk download / storing tiles on a server |
| `thunderforest`, `stadia` | no | | | allowed only on paid plans with conditions a receiver does not clearly meet |

**Showing saved tiles**:
- The base map shown has a saved set (same set id): a tile in one of its
  areas is asked from the receiver first; if the receiver has none (404)
  the source is asked as before. A tile under an area (deeper than its z:
  the set cannot hold it) is asked from the source, and while it is
  missing the area's tile is drawn enlarged (next point).
- A wanted tile that is not there (not saved at this zoom, the source not
  answering or still loading): the nearest ancestor that a saved area
  covers is asked from the receiver and drawn scaled - today's lower-zoom
  fallback, which only used tiles already loaded, now also asks for saved
  ones. So offline, zoomed in past the saved detail, the saved map shows
  enlarged instead of the grid.
- Saved sets that are not one of this browser's provider's layers (another
  provider's, a Custom source set up in another browser, a file set) are
  extra rows of Layers -> Base map, after the provider's own, marked as
  saved; picking one shows only what the receiver holds (and the grid
  elsewhere). The choice is stored like any layer (`mapState.layer` =
  `saved:<set id>`) and survives the set list arriving late; a set that is
  gone falls back to the provider's first layer.
- Attribution: a set whose id is a built-in layer shows that layer's own
  attribution; any other the set's `attr` text, escaped.
- The offline notice: when the source's tiles fail and the layer shown has
  saved tiles, it says that the saved areas are shown (not "a plain grid").
- Saved tiles are loaded with `fetch` + `X-Kraken-Token`, never `<img>`.

## 7. Receiver: design notes and tests

`src/offline_maps.cpp` (`include/offline_maps.hpp`, namespace `offmap`);
the routes are in `src/networking/websocket_server.cpp` (`om_*` helpers),
the commands enter at `ControlHandler::apply_command`.

**Threads.** No SQLite call runs on the uWS loop thread. The routes parse,
check Host / Origin / token and hand the request over; the answer comes
back with `loop->defer` (dropped if the client went away).
- One writer thread owns every write connection and does, in order: the
  commands (`OFFMAP_*`, answered with the ack), queued tile posts (up to
  256 in one transaction per set), placing an upload, the chunked
  deletions, the folder scan (every 10 s and after each change), a passive
  checkpoint after 3 s idle, the state broadcast.
- Two reader threads answer `GET /maptiles` and `/maptiles_missing` from
  pooled read-only connections (3 per set, 48 in all, keyed by set id and
  a generation that a delete / replace bumps, so a reader never uses a
  connection to a removed file).
- An upload has its own thread that writes the body to its temporary file
  (the loop thread only copies chunks into a queue: paused above 16 MB
  queued, resumed below 4 MB).
- The model (sets, areas, `done`, `active`) is under one mutex, never held
  during an SQLite call or while answering / publishing.
- Queues are bounded: more than 512 posts or 1024 reads queued is 503
  with `Retry-After: 1` (the page waits and posts again).
- Broadcasts without an ack: at most one a second (a dirty flag the writer
  looks at); an ack goes out at once with the full state. A page that
  connects gets the last state (without ack) in its connect sync.

**`done`** is counted once, when the area is added (or the file opened):
per level a range `COUNT(*)` over `tiles` + `kraken_none`. After that it
grows by one for each area that covers a key that a committed transaction
made new (a tile or a mark where neither was); a tile replacing a mark,
or the other way round, changes nothing. Tiles of an area that still
exists are never deleted, so `done` only grows, and the missing scan keeps
a per-area cursor ("complete up to level L, row y") and starts there: a
half-saved 100,000-tile area answers in about 0.1 s, a full one at once.

**Deleting.** The last area of a set (or the whole set): the file is
closed and removed in the same writer step (no chunking: removing a file
is quick). Another area: one transaction removes the area row, reads the
area's keys, keeps the ones another area covers, writes `kraken_gc = 1`
and the new extent, commits - the ack goes out now. The keys are then
deleted 2000 per transaction between other work (posts and reads go on;
each chunk re-checks against the areas of that moment, so an area added
meanwhile keeps its tiles), then `incremental_vacuum(2000)` steps give
the pages back to the drive. Until a chunk reaches a tile, a GET still
serves it (harmless). A stop in the middle leaves `kraken_gc = 1`; the next
start deletes every key no area covers and clears it.

**Journal.** Created files: `auto_vacuum = INCREMENTAL`, written as
`.new-<id>.mbtiles` and renamed into place. While open: `journal_mode =
WAL`, `synchronous = NORMAL`, `journal_size_limit` 16 MB, `busy_timeout`.
A clean stop checkpoints (`TRUNCATE`) and sets `journal_mode = DELETE`, so
`offline_maps/` holds plain files that can be copied to another receiver.
A crash (SIGKILL) keeps every acknowledged tile (the `-wal` is replayed
at the next open); `synchronous = NORMAL` can lose the last transactions
on a power cut, never corrupt the file.

**File sets (somebody else's SQLite).** Opened read-only
(`SQLITE_OPEN_READONLY`), `SQLITE_DBCONFIG_DEFENSIVE`, `TRUSTED_SCHEMA`
off, triggers and extension loading off, `query_only`, `mmap_size = 0`,
`cell_size_check`, cache 2 MB; limits: a value 4 MB (a bigger blob fails
with "too big" and is a 404 for that tile only), SQL 1 MB, expression depth
200, compound select 50, VDBE ops 250,000, no ATTACH, 64 variables; a
progress handler stops a query after 2 s (a tile), 10 s (a scan); an
authorizer allows only SELECT / READ / FUNCTION / RECURSIVE. Metadata is
read as `substr(value, 1, 1024)` of the known names only, at most 100
rows. A file that fails is listed `usable: false` with the reason (tested:
a recursive view as `tiles`, a slow view, 100 MB metadata, a trigger,
wrong column types, 100,000 metadata rows, a 100 MB tile).

**No-tile marks.** The receiver never writes a mark on its own: a mark is
stored only from a `POST ...?none=1`, the page posts it only for a tile
that the missing list named (one the set did not hold) and that the
source answered 404 / 204 for, and a post is never retried by the
receiver. Two posts for one key are applied in arrival order (the last
wins); only one `who` saves an area at a time (409), so a mark can replace
a stored tile only if two areas of one set overlap and two pages save them
at once, each having been told the key was missing.

**Uploads** go to `offline_maps/.upload-<ms>-<n>.part` (created
exclusively), are `fdatasync`ed, then checked by the writer with the same
reader a file set gets (415 + the reason), refused if the name or id is
taken (409) or 64 sets exist, renamed into place and the folder fsynced.
Free space is checked from the `Content-Length` before the body (507).
Leftover `.upload-*` / `.new-*` files are removed at start.

**Measured** (x86 dev machine shared with other builds, load average
~55; a Pi is slower - the numbers compare, they promise nothing):
a 100,000-tile ADD acks in 0.07 s; posts ~900 tiles/s with 2 clients and
~1,060/s with 8; missing on an empty / half / full 100,000-tile area 0.01 /
0.1 / 0.01 s; the 64 x 200 state ~3 MB (see the test record); the 1 Hz
`{"map":...}` broadcast keeps its cadence while the store is slow.

**Tests** (scratch scripts of the job; outputs carry the commit): the
contract (122 checks), coverage against `coverage_vectors.json` plus
randomized areas, store invariants with randomized ADD / post / DEL /
RENAME sequences, SIGTERM / SIGKILL during posts and deletions, hostile
file sets, uploads, security (traversal, HTML / SVG bodies, Host / Origin,
the token on all four routes, `OFFMAP_ADD` in `doa_settings.json` not
run, the assistant refused), the loop-thread cadence, scale, and an
ASan + UBSan build through the suites. Mutant builds (coverage `>=`,
a shifted level, no wrap, deleting all / no keys, a wrong `done`, no
throttle, no `who` check, no sniffing, the store on the loop thread) each
make their suite fail.

## 8. Page: design notes and tests

(written by the page's author)
