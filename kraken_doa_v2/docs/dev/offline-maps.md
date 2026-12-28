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
  `OFFMAP_FREE_RESERVE` 512 MiB kept free on the drive, `OFFMAP_MAX_SETS` 32,
  `OFFMAP_MAX_AREAS` 64 per set (64 x 200 made a state message of 2.15 MB,
  past the socket's 2 MiB send limit, where uWS closes the socket; 32 x 64
  with every text at its cap in 4-byte UTF-8 and every number at its widest
  is at most 1,900,352 bytes - 59,354 a set; 55,649 measured for one set
of 64 areas with every text `OFFMAP_ADD` takes at its cap - and a
  `static_assert` on `STATE_MAX_BYTES` in `offline_maps.cpp` keeps a change
  of a limit or a cap from passing 2 MiB).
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
  `name`, `format` (the first stored tile's - "first" asked of the file
  itself while the set's count is not known; `png` until then - a source
  that mixes kinds, as USGS Topo does (PNG at the lowest zooms, JPEG
  below), keeps the first one's name there; every tile is served with the
  type of its own bytes, so only an outside reader that trusts `format`
  could mind), `minzoom`,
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

Every request to these routes must carry the header `X-Kraken-Offmap: 1`
(403 without; the pattern of `X-Kraken-Export`): a browser lets another
site's page send neither this header nor read the answer, so with no API
token set such a page can still not find out which tiles are saved (which
would give the station's whereabouts away) nor disturb a save through
`maptiles_missing`. Every answer also carries
`Cross-Origin-Resource-Policy: same-origin`.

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
  `who` names the page that is saving (required: 400 without); while
  another `who` was active on the SET - any of its areas - in the last
  15 s: 409. One page saves from a source at a time, whatever the tab or
  device: the source's pace is kept per receiver, not per tab.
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
8. A set is its `.mbtiles` file and nothing else: journal files
   (`-wal`, `-shm`, `-journal`) without their main file are removed, at
   every look at the folder and before a new file of that name is put in
   place (a stale journal would otherwise be replayed into the new file).
9. Ids of file sets are worked out afresh from the whole folder at every
   look (managed files first, then file names in byte order): a collision
   that has ended frees the id. A `~n` set is never usable.
10. The receiver writes only to files that pass as managed on a read-only,
   hardened first look (the marker, the four tables as real tables, every
   area row within the limits); anything else - a file from elsewhere, a
   managed file with a damaged area list ("not usable", with the reason) -
   is never opened for writing. A managed file copied from another
   receiver is a managed set here too.
11. After any stop (clean, killed, power cut) and restart, a managed file
   holds exactly the stored tiles its areas cover - also when several
   deletions were queued.
12. The free-space reserve holds against what is announced, not only
   what is written: uploads in flight count with their whole length, a
   batch of posts with its sum. At most 2 uploads at a time (503 for a
   third).
13. A symbolic link named `x.mbtiles` to a regular file is followed on
   purpose (a large file kept on another drive); Delete removes the link.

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
   If the source does not allow it (any of them, the default OSM too): no
   sentence and no `?` - only the heading and the **Map source…** button
   (Setup Settings → Map), whose tip carries the reason as plain text: the
   source's sentence, the quote from its terms, then what works instead
   (the sources that allow it, a Custom source, an MBTiles file, Download
   a map) (fix P1, the user: the refusal sentence and its `?` go). A saved
   map shown keeps "The map shown is a saved one." with its `?` - a saved
  map the user picked in Layers; a saved map the page draws by itself
  (below, *Saved maps used by themselves*) does not change this box: it
  stays on the CHOSEN online layer (its save form, or the Map source…
  button for a source that does not allow saving).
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
from this source".

Rules added by the review (2026-12-16):
- **The gate is decided on the address the browser will really ask.**
  Every tile URL, fully expanded (`{key}`, `{s}` and all), is parsed with
  the browser's own `URL` parser - the one `fetch` uses - and its
  `hostname` (lower case, a trailing dot dropped) is checked against the
  hosts that forbid saving, by registrable domain and every subdomain
  (the providers' aliases too: `osm.org`, ...). A hand-written host
  pattern is not a gate (the first one was passed by a backslash, a
  percent-encoded dot, a full-width letter). The check runs when Save is
  offered, when the area is made, and before every single request.
  Requests are made with `redirect: 'manual'` (as built: with `'error'` a
  redirect can't be told from a network failure): a server that passes
  requests on is not followed (it could lead to a forbidden host), the run
  stops and says that the final address is needed. This gate stops
  mistakes and casual misuse; an address literal or a private proxy of a
  forbidden source is the user's own breach, and the Custom tip says whose
  terms apply.
- **One run per source**: the receiver's 409 keeps a second tab or device
  off the same set; a page makes its `who` anew when it is a copy of a tab
  that is still open (a duplicated tab copies `sessionStorage`), and a
  copy never resumes a run by itself.
- **A tile the source will not give does not hold the run**: any other
  answer (400, ...) or a failure that repeats on the same tile 3 times
  sets that tile aside for this run; the wait after a failure is that
  tile's own, only 429 / 503 / network failures (the source asking for
  less) hold every start. The run ends "n tiles the source would not give
  (HTTP 400)" with the area incomplete and Resume to try again; such a
  tile never becomes a no-tile mark. A request without an answer in 30 s
  counts as a network failure.
- **The per-source area limit holds at Resume too**: an area larger than
  the shown source allows (made elsewhere) is not resumed from it.
- A saving run belongs to the source it started from (provider, and for
  Custom the template's hash), not to the layer shown: looking at a saved
  layer does not pause it; changing the provider or the template does.
- Only a managed set is merged with the built-in layer of the same id; a
  file set named like one is a `saved:` row of its own with its own
  credit.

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
  gone falls back to the provider's first layer. Until the receiver's list
  arrives the page asks no tile server: `mapLayerKey()` keeps the stored
  `saved:` key and `mapLayer()` gives a layer with no tiles and no credit
  (the page's own background and grid, as while MapLibre loads), so no
  reader acts on the provider's first layer (tiles, credits, max zoom, the
  Layers rows, Save this view, Google's session). When the list comes: the
  set if it is usable, else the provider's first layer. No list within
  `OFF_LIST_WAIT` = 5 s of the page's start (an older receiver, a socket
  that does not open): the provider's first layer. The list came 0.40 -
  0.72 s after the start (21 loads at load 18 - 20 on the x86 dev machine;
  a Pi is slower), so 5 s leaves room. Until fix H2 the page drew the
  provider's first layer during that wait: 9 - 16 tile requests at every
  load to a source the user had not chosen, and offline "Map tiles can't
  be loaded" for a moment (`t11_wait`).
- Attribution: a set whose id is a built-in layer shows that layer's own
  attribution; any other the set's `attr` text, escaped.
- The offline notice: when the source's tiles fail and the layer shown has
  saved tiles, it says that the saved areas are shown (not "a plain grid").
- Saved tiles are loaded with `fetch` + `X-Kraken-Token`, never `<img>`.

**Where the map in view comes from** (fix P2; `mapSrcBadge`, `#map-src`): a
badge right of the Layers button (the same row, the map's small-control
look in palette tokens, an icon and a short label; the rest in its tip; a
click opens the Offline maps panel when the receiver keeps offline maps,
nothing else). The word "map" stays in every label: a bare "Offline" next
to the top bar's Connected badge would read as "the receiver is offline".
- **Offline map** (icon `map`): everything of the view's base map comes
  from this receiver - a saved set is the base map (raster or vector;
  tiles the set lacks do not change that; tip: '"<name>" - saved in this
  receiver' and ' · data <date>' if it has one), or an online layer whose
  view lies wholly in its managed set's areas, so that no tile of the view
  was asked from the source (tip: '<provider · layer> - saved in this
  receiver'). A saved map the page draws by itself (below) adds why to the
  tip: ", in place of <provider · layer>", or "; <provider> doesn't
  answer".
- **Online map** (`globe`): the view's tiles come from the source and none
  from the receiver (tip: "<provider · layer>, from the internet").
- **Online + saved** (`globe`): both; the tip says how many of the view's
  tiles come from the receiver ("8 of 16 tiles from this receiver").
- **No internet** (`no`, warning colour): an online layer, the source does
  not answer - `mapSrcDown()`, the same test that raises the "Map tiles
  can't be loaded" notice (tiles failing and none loaded for 30 s, or a
  blocked Custom http:// URL) - and a tile of the view it failed; with
  saved areas covering part of the view the tip gives the count
  ("<provider> doesn't answer; 8 of 16 tiles from this receiver", else
  "...; nothing saved here"). Covered
  wholly while the source is down: "Offline map".
- How it is judged: `mapDrawTile` returns for each tile of the frame where
  it came from - `r` the receiver (the tile, or a saved ancestor drawn for
  a tile inside an area's footprint: in it or under it, `offCovers`), `s`
  the source, `w` still to come (the receiver's first answer, the source's
  tile loading, Google's session), `e` the source failed (nothing, or an
  old ancestor of its, drawn) - and `mapDrawNow` counts them (`mapSrcC`);
  the labels pass of a layer with labels counts too. A saved ancestor
  drawn for a tile OUTSIDE every footprint counts as the source's failure,
  not as the receiver's: with areas saved from zoom 2, the enlarged zoom-2
  tile reaches far past the area, and calling that blur "Offline map"
  would be wrong.
- Damping: a frame with any tile still to come changes nothing; a state is
  kept only for the layer (provider and layer key) it was found on -
  another layer shows no badge until its tiles settle. But the badge
  names the map ON SCREEN: a saved map drawn by itself in place of the
  chosen layer shows "Offline map" at once; when it gives way the badge
  says "Online map" at once, as the online map loads (fix round 10: it
  stayed "Offline map" until the online tiles had settled - 4.3 s after a
  drag out of the area); while a saved map is made ready under the online
  one (`mapAuto.prep`, rule (b) or (c)'s quiet switch) the badge does not
  change - "Online map", then "Offline map" (it showed "No internet" for
  2 - 5 frames there). No timer, no
  request of its own; called from `mapRenderStatus` (every frame); the DOM
  is written only when the label, the icon or the tip changes.
- No badge while the receiver's list is awaited (`mapListWait`, H2's wait,
  `OFF_LIST_WAIT` at most): before it the page can't tell which tiles the
  receiver holds. An older receiver (no offline state ever): the badge
  comes 5 s after the start, "Online map" / "No internet"; the click does
  nothing.
- Not shown in drive mode: drive mode hides the top-left row (its notice
  stays). The page has no other full-screen map mode.
- Not covered (seen in the stages, not changed): an online layer opened on
  a view inside its saved area asks the source for the view's tiles until
  the list arrives (16 requests in 0.4 - 0.7 s; offline they fail, and
  the notice says the saved areas are shown) - the badge shows nothing
  then and "Offline map" after. Waiting for the list before every online
  layer would cost each page load 0.4 - 0.7 s of map (5 s with an older
  receiver). Since A1 a page whose last view was drawn from a saved map
  by itself waits (the load mark, below); only a browser's first view, or
  one after a view drawn online, still asks.
- Tests (scratch, on 28d8fefd): `t12_src` (the Custom source on the local
  tile server as the online source, a managed set saved from it; the
  badge sampled every 100 ms and at every change): Online map (16
  requests); a page opened in the area - nothing, then Offline map; the
  view moved inside - Offline map with 0 requests to the source; half
  inside - Online + saved "8 of 16"; the source cut outside / inside /
  half - No internet / Offline map / No internet "8 of 16"; a pan out and
  back; the receiver's tiles held 0.8 s - no other word while they come;
  30 frames of a settled view - 0 DOM mutations; the click; desktop,
  390 px phone, Both, drive mode (pictures, the rectangles of the panel,
  the notice, the search box and the buttons); an older receiver - Online
  map at 5.1 s, No internet. `t12_badge`: P1 for every source that does
  not allow saving (and a Custom URL on a forbidden host); the vector,
  raster and hostile-name sets; the H2 wait. Mutants: the label from the
  layer alone (6 stages fail), no damping (the slow-receiver and the
  opened-in-the-area stages fail - "Online map" while the receiver's
  tiles come; the 100 ms pan alone does not show it on this machine), the
  DOM written every frame (66 mutations).

**Saved maps used by themselves** (A1, 2026-12-18; `mapAutoDecide`,
`mapDrawnL`, the "🗺 SAVED MAPS USED BY THEMSELVES" block). The user: a
downloaded vector map and the default online Street layer - "If an
offline map is available for the region we're viewing, it should
automatically use that offline map." The base map chosen in Layers
(`mapState.layer`, `mapLayer()` / `mapLayerKey()`) stays the user's and
is never changed by this; what is DRAWN (`mapDrawnL()`) can be a saved
map instead, decided at every frame from the view as it is:
- (a) as before: an online layer's own managed set, tile by tile
  (`mapDrawTile`), whatever the switch.
- (b) the chosen layer is a street-type online layer - key `street` or
  `dark`, any provider but Custom, or the online vector map's Vector
  (`vt:light`, with any provider; map.md "Online vector map"; the saved
  map in Vector Style's colours, `vecTheme`)
  - "Use saved maps" is on, and a saved
  vector OpenStreetMap set (schema shortbread) holds EVERY tile the view
  needs at the vector map's zoom in its COMPLETE areas: that set is drawn,
  no tile of the source is asked. An area that is not complete (done <
  total: downloading, paused, broken off, still counted - the state's
  `inc`) holds nothing for (b): a download never brings its own empty
  map; the switch comes at the broadcast that completes the area (fix
  R1, 2026-12-18). The vector map's tile zoom is `floor(z - 1)` (MapLibre's
  camera is the page's zoom - 1, 512 px tiles); past the set's deepest
  level the view counts as held only when that level is the schema's full
  detail (`VEC_FULL_Z` = 14): an area saved to detail 10 does not take a
  zoom-13 view while the source answers. Held = inside an area's
  rectangle (`offIn`) and, for an area made of cells, in its cells; cells
  not yet fetched hold nothing (`vecViewCover` / `vecHolds`). More than 600
  tiles in the view: not held.
  From the online map, (b) switches quietly (fix R6): the vector map is
  made ready UNDER the online layer (`mapAuto.prep`; `vecFrame(L, true)`),
  which stays drawn and asked, with its badge, and the page switches at
  the first frame the vector map has drawn the view (`vecDrawn()`: ready,
  loaded, its tiles in; MapLibre's `idle` asks for that frame). Not ready
  in `MAP_AUTO_PREP` = 10 s: the online map stays, tried again
  `MAP_AUTO_PREP_AGAIN` = 30 s later or at the next view that holds. (c),
  the load mark and a picked row switch at once, as before.
  With the online VECTOR map chosen the way back is quiet as well (Order 9,
  2026-12-19): when the saved map drawn by (b) or (c) gives way - the view
  left the area, or the latch ended - it stays while the online vector map
  is made ready under it (`mapAuto.vprep`, `vtoFrame(L, true)`, the two
  MapLibre maps ordered by `vtoOrder`), and the page switches at the first
  frame that map has drawn the view (`vtoDrawn()`), `MAP_AUTO_PREP` at
  most. Between the two vector maps no frame of the grid or of an empty
  map, both ways (tested: map.md "Online vector map"). Fix round 9: the
  saved map stays only while it still holds part of the view
  (`vecViewCover(.., true, true).k` / `mapRasterCover(.., true)`); when it
  holds none (Home, a search result, a long drag) the online map is shown
  at once, as it loads. The same way back from the provider's Street drawn
  while the Vector server did not answer (`vprep` id `fall`).
- (c) the chosen source does not answer (`mapAutoDn`, below) - ANY chosen
  online layer, imagery, topo and Custom too: the layer's own set, when
  it holds part of the view, stays as in (a); else the vector set holding
  most of the view (past its detail too: a tile deeper than an area's
  detail counts by its ancestor at that detail), else the raster set
  holding most of the view's tiles - drawn in place of the grid. Complete
  areas first; an area that is not complete counts only as the last
  resort - when no complete area of any set holds part of the view - and
  only with at least one tile (`S.d[j] > 0`; `vecHolds(.., inc)`,
  `mapRasterCover(S, inc)` / `offCoversDone`).
  (c)'s switch (fix round 9, raster layers too): when the latch engages
  while the online map drew something in the last frame (`mapAuto.drew`:
  a source tile drawn, or the online vector map loaded with data) and the
  map to draw is a vector set, the online map (holes and all) stays while
  the vector map is made ready under it (`mapAuto.prep` with `down`), and
  the page switches at its first frame of the view, `MAP_AUTO_PREP` = 10 s
  at most - no grid frame, no empty frame. At a page load with nothing
  drawn yet there is nothing to keep: at once.
  The online VECTOR map chosen and no saved map holding part of the view:
  the provider's Street (dark colours in force: its Dark where it has one), from its
  own source under its own rules (`mapAuto.fk`) - at once when Vector has
  nothing on screen; with something on screen (also the level before a
  zoom step, which MapLibre keeps drawing - fix round 12) only after 15 s without
  an answer (until then Vector with its holes); Vector's picture stays
  while Street's tiles of the view load (`mapAuto.fprep`, 10 s at most),
  never a frame of the grid (fix round 11). The look again at the Vector
  server goes on (map.md "Online vector map").
- Order: (b) the first vector set holding the whole view - managed sets
  first (Download a map), then file sets by name (then id); (c) the
  vector set holding most of the view's tiles, a tie by that order, then
  the raster set holding most of the view's tiles, a tie by name. A set
  the crash guard took out of automatic use is skipped.
- Imagery (`satellite`, hybrid), topo / terrain / outdoors / cycle /
  transport / landscape and Custom are not replaced while their source
  answers: the user chose a different kind of map. A view only partly
  held while the source answers: the online map.
- Colours: Layers -> Base map -> Vector Style (Auto / Light / Dark,
  always shown; Orders 14 / 15) decides them for the online Vector layer
  and every saved vector map - picked as its row, drawn by itself in place
  of an online layer, made ready under one (`vecTheme` = `vtoTh`). Auto =
  light, dark in drive mode's Night; `dark` chosen and Auto: the saved
  map drawn in its place is dark; Light / Dark picked win everywhere,
  drive mode too. What stands in for Vector follows the colours in force
  (the provider's Street, its Dark when dark).
- Damping (`mapAutoVec`): the set drawn by (b) - known by its id and
  content (`mapAuto.sid` / `gen`), never by the object: every state
  broadcast makes new `offSets` entries (fix R7) - is kept while it holds
  the view (another set first by order does not take over), and once it
  does not, for `MAP_AUTO_LEAVE` = 400 ms more while it still holds part
  of the view. Why: the vector map's tiles halve in size at every integer
  zoom, so a view can need a few more of them at z 13.0 than at 13.2 or
  12.8 - zooming out over a set saved to zoom 14 (stage `zoom`) the
  Vaduz view was held at every step but 13.0 and from 11.8 on; without
  the delay a zoom through 13.0 switched to the online map and back. A
  view left wholly (nothing held) switches at once. A pan over an area's
  edge switches once there (one switch each way, sampled every 100 ms and
  at every change of the badge). The vector map put away is kept hidden
  for a minute (`vecHide`), so a pan back draws at once.
- **The switch**: Layers → Base map → **Use saved maps** (`autoSaved` in
  `kraken_map`, per browser like the other Layers rows; on by default;
  shown once the receiver keeps offline maps). Off: (b) is off; (a) and
  (c) stay - a grid is never better than a saved map.
- **The source does not answer** (`mapAutoDn`; fix R2 - R4 and its
  amendment, 2026-12-18, replacing the rule of before). The latch belongs
  to the CHOSEN SOURCE: `mapSrcKey()` = provider id, layer key, its key,
  the Custom URL - any change of those (a Layers pick, Setup Settings'
  Save) drops it at once (`mapAutoDnDrop`; the failed tiles are asked at
  once), and the new source is asked like any source.
  - It ENGAGES (`mapAutoDown`, from the last frame of this source,
    `mapSrcC.k`, and `mapSrcDown()`'s timing - an error in the last 60 s,
    nothing loaded for 30 s; at a page load with every tile failing: at
    once) when (i) no tile of the view is drawn from the source and one
    failed, or (ii) some are drawn and some failed AND one check request
    for a failed tile (`mapAutoCheck`: `fetch` no-cors, no credentials,
    the default cache mode, aborted after 10 s) is REJECTED - the network
    does not reach the source. A check answered, whatever its status: no
    latch, and the tiles failing then are quiet for `MAP_AUTO_QUIET` =
    5 min (`mapAutoDn.quiet`; each failed tile keeps its own retry pace).
    A tile that starts failing later may be checked - at most one check a
    minute per source (`MAP_AUTO_CHECK_GAP`, from the check's start; fix
    round 9, before it the whole source was quiet). One missing tile among
    loaded ones never brings a saved map. The online vector map (fix
    round 11): the same rule, judged per request by its own loader
    (`vtoDownWhy`): (i) nothing of it on screen and no usable
    answer for 30 s, or a pause ending more than 15 s from now; (ii) a
    request got no answer and the check after it (its style address, a
    CORS request with no redirect followed - a no-cors one that follows
    none is refused by the browser -, judged at its headers, 8 s) got none
    either. Everything else
    is a hole. Its latch has no check or verify of its own: it holds while
    (i) / (ii) hold, its probe 3 s after, doubling to 5 min, and at once at
    the browser's `online` event (map.md "Online vector map").
  - No request to a map source carries no-cache headers (OpenStreetMap's
    tile usage policy): no `cache: 'no-store'` / `'reload'` /
    `'no-cache'`. A FAILED tile is not in the browser's cache, so asking
    one tests the network; a cached error answer counts as answered.
  - The probe (`mapAutoProbe`): ONE tile of the chosen layer through the
    tile loader's own image path (`mapTile` / `mapTileLoad`: an image with
    a size; an HTTP error, HTML or a cut connection is a failure) - 15 s
    after the latch, doubling to 5 min. It goes round the view's tiles: a
    FAILED one not asked yet in this round first (nearest the centre),
    then any not asked yet, never the same tile twice in a row while the
    view has others (fix round 10: it asked a tile the source does not
    have - a view at the edge of its coverage - for ever). On a failure
    the latch stays: nothing else is drawn in between.
  - The way back is quiet (`mapAutoVerify`, the mirror of (b)'s switch): a
    tile of the source loading (the probe's, or one of its own) - the
    saved map and the badge stay while the view's source tiles are asked
    once in the background; when they have settled (or after
    `MAP_AUTO_SETTLE` = 20 s): none failed -> the online map (the one
    switch) and the pace reset (the next outage probes from 15 s); none
    loaded -> still latched, the pace doubling; some of each -> the check
    request: rejected -> still latched; answered -> the online map (the
    missing tiles are the source's own). This also covers a probe that only
    the browser's cache answered (the centre tile at a page load with the
    `|down` mark): the view's other tiles fail, and from there the probe is
    a failed tile.
  - The badge's "No internet" needs the latch, or no tile of the view
    from the source (one 404 among loaded tiles is not "No internet").
  - Numbers (stages `r24_*`, section 11): every tile 403 -> the saved map
    at once at load, 2 source requests in the next 120 s (the probes at
    15 and 45 s), not one sample of anything else; one 404 among the
    view's tiles for 3 min -> never latched, never the saved map; the
    connection cut -> 3 probes in 135 s.
- **The map library** (fix R5): a load of MapLibre that failed (`vec.lib`
  'err') is asked again by itself while a rule would draw a vector set
  (`vecLibRetry`: 15 s, 1 min, 5 min, then every 5 min); meanwhile (b)
  leaves the online map and (c) takes the raster set holding most of the
  view, else the grid. No WebGL (`'fail'`) stays out for good (the row says
  so).
- **Page load** (`mapAutoMark`, localStorage `kraken_map_auto` =
  `<set id>|cover` or `<set id>|down|<source>` - the source a 12-digit
  digest of `mapSrcKey`, no provider key in it): kept while a saved map is drawn by
  itself, removed when the receiver's list says the view is drawn online.
  At load with the mark and an online layer chosen, the page draws its
  grid (`MAP_WAIT_L`) until the list arrives (`mapListWait`, at most
  `OFF_LIST_WAIT`), then by the rules: no request to another host before
  the saved map is drawn. A `|down` mark latches "does not answer" at
  load and probes at once - only when the chosen source is the one it
  names (fix round 10: another tab's outage of Street latched a Vector
  layer that was never asked, and Street was asked in its place); for
  another source, or a mark without one (pages before), the load goes as
  with a `|cover` mark. A vector set's cells still on their way: the
  grid up to 3 s more instead of the source (with the mark, or while no
  online tile has loaded yet). Without the mark: as before (the list's
  0.4 - 0.7 s of source requests).
- **The crash guard** covers a set the page draws by itself: strikes as
  for a picked set (`vecMake`); at load a record with `n >=
  VEC_GUARD_STRIKES` for the set the page is about to draw by (b) / (c)
  trips too (`vecTrip(sid, true)`): the set goes into `kraken_vec_noauto`
  (`{<set id>: <gen>}`), the chosen layer stays chosen and stored and is
  drawn, and the notice names the set ("The saved map "<name>" failed to
  draw n times - pick it in Layers to retry."). The mark goes when
  the set is picked and survives (`vecSurvived`: the guard's survival,
  also the hidden-and-drawn path), or when its content changes (its gen
  differs from the one kept). No expiry (a set that really crashes the
  page must not come back by itself), but a lasting sign (fix R8): its
  row in Layers reads "failed to draw" (title "Failed to draw twice - pick
  it to retry."), and the badge's "No internet" tip names it ("<name>"
  failed to draw) in place of "nothing saved here" when it holds part of
  the view (`mapNoAutoHolds`, `vecOut`).
- **Layers**: the chosen row stays checked; the row of the map drawn in
  its place is marked - its "saved" tag reads "saved · shown" (a
  provider's own managed set has no saved: row: its own row gets a
  "shown" tag).
- **Who reads what.** DRAWN (`mapDrawnL()`): the tile loader and
  `vecFrame` (`mapDrawNow`), the tile zoom (`mapLayerMax(L)`; Google's
  dynamic limit `mapDynZ` only while its own layer is drawn), the credit
  line (`mapAttrUpdate`; `mapAttrDyn` asks the provider only while its
  layer is drawn), the overlays' light / dark (`light`), the badge, the
  offline notice (no "can't be loaded" notice while a saved map is drawn
  because the source does not answer - the badge says it), the panel's
  "shown" marks and outline colours (`offRender`), Google's session
  check, the Layers "shown" mark, the vector style (`vecTheme`). CHOSEN
  (`mapLayer()` / `mapLayerKey()`): the stored layer, the Layers radio,
  Save this view (`offRenderSave`, `offSave`), the crash guard's
  stored-layer trip and `vec.prev`, the H2 wait (a stored `saved:` key),
  the probe's tile, the badge's "in place of". Drive mode reads no layer
  (the badge row is hidden there; Style Auto follows Day / Night). The
  zoom limits are `MAP_MIN_Z` / `MAP_MAX_Z` for every layer. The map has
  no PNG export.
- Tests (scratch `PV/t/t13_auto.py`, on 23d15435, 37 checks; the page as
  shipped with default settings, a fresh browser profile per stage, the
  osm provider's own sources - `tile.openstreetmap.org` and
  `*.arcgisonline.com` - answered by the rig with a generated PNG or
  failed, and counted; every other request to another host failed and
  counted; fixtures: the Vaduz vector file set, a managed copy of it
  named after it, a managed vector area saved to detail 10, the managed
  two-cell set): `cover` - the saved map drawn, Street stays checked and
  stored, the badge and its tip, the credit, the Vaduz row "saved ·
  shown", Use saved maps on, Save this view on Street (Map source…), 0
  source requests after the list (16 before it: no mark yet); `pan` - out
  over the edge and back in 0.1-tile steps: one switch each way, the
  badge Offline map → Online map → Offline map with nothing between, half
  the view on the area: online; `zoom` - out 15.4 → 10.6 and in: one
  switch each way (at 11.6), stopped at 13.0 (not held): online, at
  12.8: the saved map; `d10` - detail-10 area at zoom 13: online; the
  source cut: the saved map past its detail (26 s after the cut), the
  badge's reason, no "can't be loaded" notice; `sat` - Satellite with the
  set covering: satellite; cut: the saved map, Satellite stays chosen;
  the probe's pace (above); back: satellite; `switch` - off: online over
  the area (kept), on: the saved map; `two` - the managed set before the
  file set; `phone` - 390 px; `dark` - Mapbox Dark chosen, Style Auto: the
  dark style; `load` - the mark kept; stored Street, the mark, the list
  held 3 s: 0 requests to another host until the saved map is drawn
  (4.3 s); a stale mark outside every area: nothing before the list,
  then online, the mark gone; `crash` - three crashed loads: the third
  makes no vector map, the notice names the set, the mark; a later load
  stays off it; picked and survived: used by itself again; `trippick` -
  a PICKED set trips with the internet off: Street, the tripped set not
  drawn by itself in its place, the notice; picked and survived: back in
  automatic use. Mutants (each caught): rule (b) for every layer kind
  (`sat` 4 fail), no whole-view test (`pan` 2), no load mark (`load` 2:
  16 requests), the guard not covering a set drawn by itself (`crash` 4),
  a picked set's trip not taking it out of automatic use (`trippick` 2),
  the probe at the view's pace (`sat`: 3,006 requests in 50 s).
  `t10_guard` (the picked set's guard) runs with Use saved maps off and
  the osm sources answered: with the default on and every outside
  request failed, A1 draws a saved map by itself in place of the layer a
  trip falls back to (its 6 checks of the trip's aftermath then differ -
  the interplay is `trippick`); `t11_wait`'s control removes the load
  mark an earlier part of its browser left.

**Texts moved out of the page** (2026-12-18). The page's texts are short:
a title says what the control does in one sentence, a `?` tip two or
three, a refusal what happened and what to do. What they explained
before lives here:
- **Why a source can't be saved**: `OFF_NO[k][0]` is the only sentence
  shown (the Map source... button's title: "<sentence> - pick another
  source."; Download a map's refusals). `OFF_NO[k][1]` is now empty; the
  quotes it held, from each source's terms:
  - `osm`: tile usage policy: "Offline use is not permitted on
    tile.openstreetmap.org. Features such as "Download city/country for
    offline use" or "Save area for later" ... are therefore prohibited."
  - `esri` (also OpenStreetMap + Esri's Satellite): "YOU MAY NOT
    Systematically harvest basemap tiles through any method other than
    using Esri Content Packages" - offline only in Esri's own software.
  - `mapbox`: product terms: "not scrape or systematically download
    Licensed Map Content" and "not export, download, cache or store" it -
    caching only on the device that asked, for up to 30 days.
  - `google`: Map Tiles API policies: "Subject to the terms of your
    Agreement, you must not pre-fetch, index, store, or cache any Content
    except under the limited conditions stated in the terms." They list
    offline uses among the uses Map Tiles API may not be used for.
  - `azure`: Microsoft's product terms for Azure Maps allow caching
    results only to reduce latency - not to serve them to several users -
    and only for a limited time.
  - `maptiler`: MapTiler Cloud terms: "Unless otherwise agreed in writing
    with MapTiler, it is prohibited to batch or excessive bulk download of
    map tiles or otherwise use the Service beyond the limits of these
    Terms." and "It is prohibited to store, save, and/or redistribute any
    map content from a server-side cache or temporary storage or by using
    a screenshot or other static image, instead of directly accessing via
    our APIs." Its guide: bulk downloading from the API requires a Custom
    plan.
  - `thunderforest`: "Absolutely no bulk-downloading ... pre-downloading,
    pre-caching or anything similar without an appropriate plan" (a paid
    plan), and "Caching proxies or other redistribution methods are not
    permitted" - a receiver showing them to other browsers is not clearly
    allowed.
  - `stadia`: bulk download only "for offline use in a mobile
    application, not to exceed 100MB" per device, with a subscription;
    "server-side caching is prohibited".
  - `here`: the HERE Platform Terms allow caching results only as long as
    their caching headers allow (satellite imagery not at all), and do not
    allow one request to serve several end users.
  - `carto`: basemap terms prohibit "downloading or extracting map content
    in bulk" and "proxying or caching the content on the server side".
  - `wikimedia`: Wikimedia Maps' terms prohibit "Excessive downloading
    (such as downloading significant areas of tiles for later offline
    usage)".
  - `opentopomap`: runs on a small server; it may be used as long as it is
    not overloaded "z.B. durch Massendownloads" (e.g. by mass downloads).
- **The sources that allow it** (`offline.why`, now a few words): USGS
  public domain, no restrictions; EOX CC BY 4.0 with a fair use policy,
  for this receiver's map, not to pass on as a dataset; LINZ CC BY 4.0,
  1,000 tile requests a minute (the page's pace keeps to it) and
  1,000,000 a month per key (every area and every browser counts; the
  page doesn't count them). A LINZ key comes from basemaps.linz.govt.nz
  without registration and expires after 90 days.
- **Save this view**: this browser fetches the tiles from the source and
  hands them to the receiver. A reload of the tab goes on by itself;
  closing the page leaves the area incomplete (Resume in the list). The
  run goes on with the panel closed, the map hidden and in drive mode.
  Areas of one map share their tiles. More tiles than the limit: zoom in
  or pick less detail.
- **Add file**: MBTiles is one SQLite file of tiles. Make one from maps
  you may store with QGIS (Processing -> "Generate XYZ tiles (MBTiles)")
  or GDAL (`gdal_translate -of MBTILES`, then `gdaladdo` for the lower
  zooms). Raster tiles (PNG, JPEG, WebP), or OpenStreetMap vector tiles in
  the Shortbread schema (gzip, zoom 0 - 14; geofabrik's
  `…-shortbread-1.0.mbtiles`); other vector tiles can't be shown. A file
  copied into the receiver's `offline_maps` folder works the same.
- **The vector row's failures** (`vecFail`) no longer name the file, the
  HTTP status or the error message; "needs WebGL" (no WebGL) is the
  only state the user can't retry. The library missing means an older or
  damaged installation.
- **The crash guard** (both notices): the numbers and the rule are in
  section 11 (`VEC_GUARD_OK`, `VEC_GUARD_STRIKES`); the notice says only
  how often it failed and how to retry.
- **The vector notices**: a lost graphics context comes from a background
  tab or a graphics reset; a 401 / 403 means the receiver's API token
  (README, "API token") is missing or old in this browser - a reload asks
  for it. Tiles not sent: the notice's title names the HTTP status or "no
  connection".
- **The badge**: a click opens Offline maps (no longer said in its tip);
  the set's name and data date are in the Layers row and the credit line,
  not in an online layer's tip.
- **Tile failures while saving**: "doesn't let web pages read its tiles"
  covers a CORS refusal and a redirect the page can't follow (the two
  look the same to a page); a key refused names no HTTP status.

## 7. Receiver: design notes and tests

`src/offline_maps.cpp` (`include/offline_maps.hpp`, namespace `offmap`);
the routes are in `src/networking/websocket_server.cpp` (`om_*` helpers),
the commands enter at `ControlHandler::apply_command`.

**Threads.** No SQLite call runs on the uWS loop thread. A route checks,
in this order, `X-Kraken-Offmap: 1` (403), Host / Origin (403), the token
(401), then parses and hands the request over; the answer comes back with
`loop->defer` (dropped if the client went away).
- One writer thread owns every write connection and does, in order: the
  commands (`OFFMAP_*`, answered with the ack), queued tile posts (up to
  256 in one transaction per set), placing an upload, the deletions'
  collection and the counting after an unclean stop (both in slices of
  about 20 ms, section 10), the folder look (every 10 s and after each change), a passive
  checkpoint after 3 s idle, the state broadcast. Nothing thrown leaves
  it (logged, the loop goes on).
- Two reader threads answer `GET /maptiles` and `/maptiles_missing` from
  pooled read-only connections (3 per set, 48 in all, keyed by set id and
  a generation that a delete / replace bumps, so a reader never uses a
  connection to a removed file).
- An upload has its own thread that writes the body to its temporary file
  (the loop thread only copies chunks into a queue: paused above 16 MB
  queued, resumed below 4 MB). At most 2 uploads at a time.
- The model (sets, areas, `done`, `active`) is under one mutex; no SQLite
  call, file-system call or answer (`Done`, publish) runs while it is held.
- Bounded: 512 queued posts and 64 MiB of queued tile bytes, 1024 queued
  reads (past either: 503 + `Retry-After: 1`); 256 queued commands (past
  it the command is refused "busy"); `GET_OFFMAP` is queued once however
  often it is sent (one look, one broadcast); a third upload: 503.
- Broadcasts without an ack: at most one a second (a dirty flag the writer
  looks at); an ack goes out at once with the full state. A page that
  connects gets the last state (without ack) in its connect sync.

**`done`** is counted once, when the area is added (or the file opened:
from the counts row a clean stop wrote, else counted again by the writer
in slices - section 10, where a count that cannot finish sets the set
aside): per level a range `COUNT(*)` over `tiles` +
`kraken_none`. After that it
grows by one for each area that covers a key that a committed transaction
made new (a tile or a mark where neither was); a tile replacing a mark,
or the other way round, changes nothing. Tiles of an area that still
exists are never deleted, so `done` only grows, and the missing scan keeps
a per-area cursor ("complete up to level L, row y") and starts there: a
half-saved 100,000-tile area answers in about 0.1 s, a full one at once.

**Deleting.** The last area of a set (or the whole set): the connections
are closed, then the file is removed, then its journals (a file that can't
be removed yet - Windows - is retried and not listed meanwhile). Another
area: one transaction removes the area row, writes `kraken_gc = 1` and
the new extent, commits - the ack goes out now. The area's keys are then
read and deleted in slices between other work (at most 2000 keys or about
20 ms of reading a slice, one transaction each; posts and reads go on),
each key tested against the areas of that moment that can overlap the
deleted one, so an area added meanwhile keeps its tiles (section 10), then
`incremental_vacuum(2000)` steps give the pages
back to the drive; they end when the free list is empty or a step freed
nothing (a file without `auto_vacuum`). Until a slice reaches a tile, a
GET still serves it (harmless; the tiles of a deleted area stay served
until collected).
The invariant (Fine rule 11): `kraken_gc = 1` means "this file may hold
keys no area covers". It is set in the same transaction that removes an
area row, and cleared only in the transaction of the last slice of the
last deletion queued for that file (several deletions share the one
flag). Opening a file with the flag queues a pass over every key of the
file, in the same slices, that deletes the keys no area covers. So after any stop the file either has the flag (and the next
open finishes the work) or holds exactly the keys its areas cover.

**Journal.** Created files: `auto_vacuum = INCREMENTAL`, written as
`.new-<id>.mbtiles` and renamed into place. While open: `journal_mode =
WAL`, `synchronous = NORMAL`, `journal_size_limit` 16 MB, `busy_timeout`.
A clean stop checkpoints (`TRUNCATE`) and sets `journal_mode = DELETE`, so
`offline_maps/` holds plain files that can be copied to another receiver.
A crash (SIGKILL) keeps every acknowledged tile (the `-wal` is replayed
at the next open); `synchronous = NORMAL` can lose the last transactions
on a power cut, never corrupt the file.
A set is its `.mbtiles` file and nothing else (Fine rule 8): a `-wal` /
`-shm` / `-journal` whose main file is not in the folder is removed at
every look (after the connections of a file that went are closed), and a
new file (created or uploaded) is put in place only after its name's
journals are removed and the removal is made durable (directory fsync):
a stale journal never meets a new file, also not at a crash.

**The first look at a file (Fine rule 10).** Every file is first opened
read only and hardened (below), with one time budget of 5 s for all its
queries. It is a managed set only with `kraken_offmap = 1`, the four
tables as real tables (not views, not virtual tables) with the keys the
receiver gives them (whole-number unique key columns, ids never re-used:
section 10) and every
`kraken_areas` row valid by the `OFFMAP_ADD` checks (a name of 1 - 60
characters, a valid rectangle, at most `OFFMAP_MAX_AREA_TILES` tiles, at
most `OFFMAP_MAX_AREAS` rows); then, and only then, it is opened for
writing. The marker with a damaged list or other tables: not usable,
with the reason.
Anything else: a file set, never opened for writing. A managed file
copied from another receiver is a managed set here too. An upload is
looked at once (the folder look takes that result).

**File sets (somebody else's SQLite).** Opened read-only
(`SQLITE_OPEN_READONLY`, `NO_CKPT_ON_CLOSE`: a reader never writes the
file, also not a WAL-mode file's `-wal`), `SQLITE_DBCONFIG_DEFENSIVE`,
`TRUSTED_SCHEMA` off, triggers and extension loading off, `query_only`,
`mmap_size = 0`, `cell_size_check`, cache 2 MB; limits: a value 4 MB (a
bigger blob fails with "too big" and is a 404 for that tile only), SQL
1 MB, expression depth 200, compound select 50, VDBE ops 250,000, no
ATTACH, 64 variables; a progress handler stops a query after 2 s (a
tile), 10 s (a scan), and the first look after 5 s in all; an authorizer
allows only SELECT / READ / FUNCTION / RECURSIVE. Metadata is read as
`substr(value, 1, 1024)` of the known names only, at most 100 rows, as
text: SQLite hands it over in UTF-8 whatever the file's encoding (UTF-16
files exist: section 10), and every text shown is cleaned (invalid UTF-8,
control and direction characters dropped). A
file that fails is listed `usable: false` with the reason (tested: a
recursive view as `tiles`, a slow view, 100 MB metadata, a trigger, wrong
column types, 100,000 metadata rows, a 100 MB tile); a file that is not
an SQLite database is listed under its file name. A symbolic link named
`x.mbtiles` to a regular file is followed on purpose (Fine rule 13: a
large file on another drive); Delete removes the link, not its target.

**Ids (Fine rule 9).** Worked out afresh from the folder at every look:
managed files first, then the others, each in byte order of the file
name; the first takes its stem's id, a later one with the same id is
`<id>~<n>` (n from 2) and never usable. A file is looked at again only
when it is new or its size / time changed (a managed file in use:
never); a file past `OFFMAP_MAX_SETS` is remembered with its size / time
and not looked at until that changes or there is room (warned once). A
set id that is not a portable file name (`fs_portable_name`: Windows
`con`, `nul`, ...) is refused by `OFFMAP_ADD`.

**No-tile marks.** The receiver never writes a mark on its own: a mark is
stored only from a `POST ...?none=1`, the page posts it only for a tile
that the missing list named (one the set did not hold) and that the
source answered 404 / 204 for, and a post is never retried by the
receiver. Two posts for one key are applied in arrival order (the last
wins); only one `who` saves from a set at a time (409 while another `who`
was active on any of its areas in the last 15 s: a `missing` request or a
stored tile keeps the window alive), so a mark can replace a stored tile
only if one page's missing lists for two overlapping areas of the set both
named the key and the source answered the two requests differently.

**Uploads** go to `offline_maps/.upload-<ms>-<n>.part` (created
exclusively), are `fdatasync`ed, then looked at once by the writer (415 +
the reason), refused if the name or id is taken or `OFFMAP_MAX_SETS` sets
exist (409, answered before the file is looked at), renamed into place
and the folder fsynced. Leftover `.upload-*` / `.new-*` files are removed
at start.

**The reserve (Fine rule 12)** holds against what is announced: an upload
is accepted only if free space, less what the uploads in flight have yet
to write, less the WAL backlog, less its `Content-Length`, stays above
`OFFMAP_FREE_RESERVE` (else 507 before the body); a batch of posts is
checked against a fresh sample less those uploads and the WAL backlog,
with a running sum, each tile counted twice (its WAL copy and its pages in
the file) its size + 1/64 + 4 KiB (the pages' own overhead and a partly
filled last page); an `OFFMAP_ADD` needs the reserve free. The WAL backlog
is what a checkpoint will still copy into the file - that space is needed
a second time, and a reader holding an old snapshot can keep the whole WAL
uncopied. Its upper bound is the `-wal` files' sizes (a file-system look,
any thread); when a batch would not fit with that bound, the writer runs a
passive checkpoint of every write connection, samples the free space again
and counts the frames still uncopied (exact).

**Measured** (x86 dev machine shared with other builds, load average
~55; a Pi is slower - the numbers compare, they promise nothing):
a 100,000-tile ADD acks in 0.07 s; posts ~900 tiles/s with 2 clients and
~1,100/s with 8; missing on an empty / half / full 100,000-tile area 0.01 /
0.07 / 0.01 s; deleting a 100,000-tile area (another area left) acks in
0.04 s, the tiles are gone 1.2 s later, reads and posts to another set go
on meanwhile (max 0.06 s); the 1 Hz `{"map":...}` broadcast keeps its
cadence while the store is slow. The limits were 64 sets x 200 areas until
that state measured 2.15 MB (past the socket's 2 MiB send limit); the
largest state now is 1.90 MB at worst (section 2).

**Tests** (scratch scripts of the job; outputs carry the commit): the
contract, coverage against `coverage_vectors.json` plus randomized areas,
store invariants with randomized ADD / post / DEL / RENAME sequences,
SIGTERM / SIGKILL during posts and deletions, hostile file sets, uploads,
security (traversal, HTML / SVG bodies, the header, Host / Origin, the
token on all four routes, `OFFMAP_ADD` in `doa_settings.json` not run, the
assistant refused), the loop-thread cadence, scale, the fix round's rules
(randomized save / kill / stop / remove-by-hand / delete / upload
sequences for rule 8; several deletions + a stop at a random moment for
rule 11; every order of five folder operations for rule 9; files from
elsewhere byte-identical after a look; the reserve on a tmpfs, a reader
pinning the WAL; the `who` window per set), and an ASan + UBSan build
through the suites. Mutant builds (coverage `>=`, a shifted level, no
wrap, deleting all / no keys, a wrong `done`, no throttle, no `who` check,
the old per-area `who` check, no sniffing, the store on the loop thread,
no journal removal, the old one-deletion flag, no header check, uploads in
flight not counted, no running sum, the WAL backlog not counted, no vacuum
bound, a read-write first look) each make their suite fail (the test
record says which did).

## 8. Page: design notes and tests

Written 2026-12-16 by the page's author (`kraken_doa.html`, section "🗺 OFFLINE
MAPS", right after `mapRenderStatus`; the providers in `MAP_PROVIDERS`).

**Code map.**
- Globals block: `offState` (the last `offline_maps` state), `offSets`
  (set id -> `{s, a, L, key}`: `a` an `Int32Array` of six numbers an area -
  what the draw path reads, no objects per tile -, `L` the layer object of a
  usable set with areas, `key` the areas' signature for cache purging),
  `offRun` (the area this page saves), `offTileOkAt`, `offCid` (the Custom
  template's cached hash), `offReady` (set at the end of the section: the
  draw path can run before the section is evaluated, so everything it calls
  is a function declaration that uses only globals).
- Coverage: `offIn` (contract section 2, integers only), `offHas` (any area
  of a set), `offCount`, `offAreaOk` (an area of the state that fails the
  contract's checks is neither drawn nor saved to), `offViewRect`
  (section 6). UNDER is not a function: `mapDrawTile`'s walk up the
  ancestors (`Math.floor(x / 2^up)`) finds the saved one.
- Set ids: `<provider>.<layer>`; Custom `custom.` + 8 hex of `offSha256`
  (a synchronous SHA-256 of the trimmed template's UTF-8 bytes - the draw
  path needs it at once, so no `crypto.subtle`).
- Drawing: `mapDrawTile(urlf, tz, x, y, sx, sy, size, fallback, S)` - S is
  the saved set of the layer shown (`offSetShown`). A tile IN an area is
  asked from the receiver first; until its first answer the source is not
  asked (no double fetch); a 404 (an `err` with `nf`) lets the source go. The
  fallback walk goes up to zoom 0 when S is set (6 levels otherwise, as
  before); of the saved ancestors only the nearest is requested a frame, and
  past one the receiver has none of (404) the next one up. `saved:<id>`
  rows: `urlf` is null - only the receiver is asked. Saved tiles load with
  `fetch` + `X-Kraken-Token` -> `createImageBitmap` (`offTileLoad`); they
  share the 400-entry tile cache, keyed `maptiles/<id>/<z>/<x>/<y>`, and the
  back-off of failed tiles (15 s doubling to 5 min). A set whose areas
  change or that goes is purged from the cache; at a run's end the 404s of
  its set are purged (asked again).
- `mapRings` counts a saved tile as a loaded one (light map -> dark rings);
  the attribution of a `saved:` layer is its own (`mapAttrDyn` skips the
  provider's dynamic credit).
- The gate (fix round 1: it works on the address the browser will ask,
  not on the template's text): `offGateUrl(u)` - `new URL(u)` (a URL the
  parser refuses is not requested), http(s) only, `hostname` lower case
  with trailing dots dropped, refused when it is one of `OFF_NO_HOSTS`'
  registrable domains or a subdomain of one (frozen; [owner key, domain]:
  OpenStreetMap, Esri / ArcGIS, Mapbox, Google, Microsoft / Azure / Bing,
  MapTiler, Thunderforest, Stadia, HERE, and Carto / Wikimedia /
  OpenTopoMap for Custom URLs). `offAllowed(pid, lk)`: the provider has
  `offline`, is not in `OFF_NO`, and the layer's expanded URLs (zoom 2,
  x 0 - 2: every `{s}` subdomain, the key filled in) all pass the gate and
  the mixed-content check - at Save offered, at area creation, at Start /
  Resume, and before EVERY source request (`offSrcUrl`, which also requires
  the source the run started from - provider, layer, the Custom
  template's hash). A source request uses `redirect: 'manual'`: a redirect
  is never followed (an `opaqueredirect` / 3xx stops the run, "sends the
  requests on to another address"). The contract named `redirect:
  'error'`; `manual` was taken because an `error` redirect is a
  `TypeError` like a network failure - the page could not say why it
  stopped. URLs are never passed around or stored.
- Engine: `offStart` / `offGo` / `offPump` / `offMissing` / `offTile` /
  `offPost` / `offFail` / `offEnd`; clock `offT` ({now, wait}: the tests
  replace it). `offSlot` reserves a start at `max(notBefore, nextStart)`
  and sets `nextStart = now + pace`; after the slot a start is re-checked
  against `notBefore` (a failure that arrived meanwhile).
  Failures (fix round 1, `offFail`): two kinds. A failure of the SOURCE
  (429, 503, no connection, no answer in 30 s) holds every start: the tile
  goes back to the front, Retry-After (seconds or a date, capped at 10 min)
  when the server exposes it (`Access-Control-Expose-Headers`), else 2 s
  doubling to 60 s by failures in a row. A failure of one TILE (other 5xx,
  408, a body that is not an image, empty, too large, cut short) waits on
  its own (`later`: 2 s doubling by its strikes) while the others go on.
  A tile's 3rd strike sets it aside; a code that is not retryable (any
  other 4xx, e.g. 400) sets it aside at once. 5 in a row pause, where "in
  a row" counts every source failure and each tile's FIRST failure - a
  tile's own retries are its strikes, not counted again (so a few bad
  tiles at the end of a list don't pause the run). A run whose missing
  tiles are all set aside ends paused: "n tiles the source would not give
  (HTTP 400) - Resume tries them again"; Resume clears the strikes. A tile
  set aside never gets a no-tile mark (a source error never makes one).
  The bound tested: done within baseline + k x 3 x (pace + step) + 6 s for
  k bad tiles, each asked at most 3 times. The 30 s limit
  (`OFF_TIMEOUT`) aborts the request and counts as a source failure.
  The CORS check (no request of its own: a `no-cors` request cannot
  refuse a redirect): a `TypeError` before any tile of the run succeeded,
  once a run, is counted as a source failure; then, if the map shown is
  the run's source (not a `saved:` layer) and drew a tile of it in the
  last 60 s, the server answers but a page may not read it - stop "CORS,
  or a redirect". Posts are retried on 503 / network 4 times (1, 2, 3, 4 s). The
  next `missing` batch is asked only when nothing is out (so the receiver
  never lists a tile still in flight); a receiver that lists the same first
  tile 3 times after storing pauses the run (no endless loop).
  `who`: sessionStorage `kraken_offmap_who` (per tab, survives a reload),
  held by a Web Lock `kraken_offmap_who_<who>` (`offWhoInit`). A browser's
  Duplicate tab copies sessionStorage: the copy finds the lock held (2.5 s
  wait), takes a new `who` and forgets the copied run - it never resumes by
  itself; a reload gets the lock back (the old document released it). No
  Web Lock API: fails closed (a new `who`, no resume). Every `maptiles*`
  request carries `X-Kraken-Offmap: 1` (`offHdr`: fetch, POST, the upload
  XHR); a 403 shows the receiver's own text. The receiver's `who` window
  is per set: a 409 pauses "Another page is saving from this source right
  now".
  The run: sessionStorage `kraken_offmap_run` - after a reload the same tab
  goes on by itself once the first state arrives (a paused one stays
  paused). The run belongs to its source: a `saved:` layer shown does not
  pause it (only another source shown, by `offSrcUrl`). The area limit is
  checked at Start, at Resume and after a token (`offOverLimit`); a row
  over its source's limit says "too large for this source".
- Commands: `offCmd(prefix, obj, cb)` with a random 12-character `req`;
  waits for its ack (15 s, then "the receiver did not answer"); while a
  remote sync is applied (`send()` drops) it goes a moment later. Nothing
  changes in the page before the receiver's broadcast.
- Panel: `offPanelBuild` once, then `offRender` (from `mapUpdateControls`,
  and `offRenderSoon` - 150 ms - from `mapDrawNow` so the counts follow the
  view; no DOM work in the draw path); a block whose HTML changed is
  morphed in place (`offMorph`: rows keyed by `data-k`, the same element
  kept for the same control, so a press across an update acts and the
  focus stays; focus restored by its `data-act` / `data-area` key). Fold
  and close are buttons (Tab, Enter / Space); after a dialog the focus
  goes back to the control that opened it. One delegated click listener
  (`data-act`, `data-set`, `data-area`). Save is disabled until its ack (a
  double click makes one area). Save not offered: a "Map source…" button
  opens Setup Settings on the Map tab. An upload has a Cancel. The free
  space shown is the receiver's `free_bytes` less its 512 MiB reserve.
- Every number of the state goes through `offI` / `offN` / `offB` (finite,
  rounded; else 0) and every text through the one escape helper; a crafted
  state with HTML in every field draws nothing of it. Only a MANAGED set
  merges with the built-in layer of the same id (a file named
  `usgs.topo.mbtiles` is a `saved:` row with its own credit).
- Drawing per frame allocates nothing (`offDraw`: inline screen math, the
  dash arrays and label widths cached). Area names go inside the visible
  outline, clear of the top-left column (`offColR`, measured by a
  ResizeObserver - not in the draw path), else not drawn. ImageBitmaps are
  closed on eviction (unused for 1 s) and on purge.
- A receiver 404 for a tile of an area being saved is asked again only
  after that area's `done` grew (`t.gate`), through a token bucket of 4 a
  second (no bursts while viewing a save).
- The offline notice: with any panel of the top-left column open it moves
  into that column (`offNoticePlace`, above the panels; not in drive mode,
  whose `--dv-*` placement stays), so it is never under a panel; with
  saved sets and none for the layer shown it ends "a saved map is under
  Layers → Base map". Every third-party text (set / area / file names, attr, why,
  the receiver's refusal text) is escaped or set as text, and loses the
  bidi controls (U+200E/F, U+202A-202E, U+2066-2069: an RTL override made a
  name read as another); names the page sends lose them too.
- What `OFFMAP_ADD` carries: the set's id, name (built-in: "<provider> ·
  <layer>"; Custom: the template's host with any `{key}` removed), attr (the
  layer's attribution as text), max, light, bg - never a URL, a template or
  a key.

**Choices where the contract left room** (reported to the coordinator):
- A tile IN an area is asked from the receiver first; a tile UNDER one from
  the source, the saved ancestor drawn enlarged while it is missing (agreed,
  written into section 6).
- The detail choices start at the view's own zoom (rounded); the default is
  two levels past the view within the limit. zmin is always 2 (or the
  chosen zoom if lower).
- A Custom URL on a forbidden source's host is refused (not in the
  contract's table: a Custom URL is otherwise "the user's own"); carto,
  wikimedia and opentopomap are refused on that path too (their terms, in
  `OFF_NO`'s tips).
- The default name of an area: "Area at <lat>, <lon>" of the view's centre.
- The estimate: the set's `bytes / tiles` once it has tiles (bytes include
  the journal and the file's overhead - a small set over-estimates), else
  the source's `kb` (Custom / USGS 20, EOX 25, LINZ 30 KB).
- Resume of an area another page saved: offered when the area is not
  `active`; the receiver's 409 decides.
- Add file: the name is made safe in the page (`[^A-Za-z0-9._-]` -> `_`,
  48 characters) before the upload; the receiver's own checks still apply.

**The new providers** (each its own commit; the facts as read on
2026-12-16):
- **USGS The National Map** (`usgs`: Topo, Imagery; USA; no key). "Map
  services and data downloaded from The National Map are free and in the
  public domain. There are no restrictions" (usgs.gov FAQ). Both services'
  metadata (`MapServer?f=json`): `maxScale` 9027.98 = zoom 16; the Imagery
  service: "visible to the 1:9,028 zoom scale"; `exportTilesAllowed` true.
  Credit as the services' `copyrightText` begins ("USGS The National Map";
  "USDA, USGS The National Map: Orthoimagery").
- **Sentinel-2 cloudless 2016 by EOX** (`eox`: one layer; world; no key).
  The 2016 layer is CC BY 4.0 (later years are non-commercial). The FAQ:
  "EPSG:3857 (Web Mercator): zoom levels 0-14"; conditions include "Accept
  that a Fair Use Policy applies", "spread out your requests rather than
  sending large batches all at once" and "Do not resell or redistribute the
  raw source tiles as a standalone GIS dataset" - so 100 ms between
  requests, 20,000 tiles an area, and one clause in its tip ("for this
  receiver's map - not to pass on as a dataset"). Credit from the WMTS
  capabilities: "EOxCloudless https://cloudless.eox.at by EOX IT Services
  GmbH (Contains modified Copernicus Sentinel data 2016 & 2017)" (the
  2016 layer's own credit; the page shows it so).
- **LINZ Basemaps** (`linz`: Aerial, Topographic; New Zealand; key
  required). CC BY 4.0; LINZ's attribution page: "Your product must always
  visibly show attribution and link to the LINZ copyright statement and the
  Basemap's custom attribution text." The key: LINZ's technical page says
  "Standard access ... do not require registration. A dynamic API key is
  allocated to you." and "Standard API keys expire after 90 days. ... Visit
  our app at https://basemaps.linz.govt.nz after 90 days to grab your new
  key" - access without registration, not without a key, so the key is
  required (two test tiles without one did load: that is not a written
  permission). Limits: "1,000 tile requests per minute and 1,000,000
  requests per month", rate-limited "at the API token and IP address
  level" (HTTP 429) - so 200 ms between requests (300 a minute) and 50,000
  tiles an area. Aerial: "Web Mercator 0 - 22". Topographic is LINZ's
  `topo-raster` tile set (basemaps-config: NZ Topo250 to zoom 12, Topo50
  from 13); its deepest zoom 16 is an estimate from the 1:50,000 maps (not
  stated by LINZ). Its attribution ("LINZ CC BY 4.0 · NZ Topo50 / Topo250")
  is not LINZ's own wording - LINZ's "custom attribution text" for that
  tile set was not found.

**Tests** (2026-12-16; headless Chromium over DevTools against a TEST build
of kraken_doa from before this feature, with the receiver's side replaced
by a Python model of sections 2 - 5 through DevTools Fetch interception;
every request outside the page's own origin intercepted - none reached a
real map source). Scripts in the job's scratch folder (not committed):
- Suite 1, coverage: the page's `offAreaOk`, `offCount`, `offIn`, `offHas`,
  `offViewRect` and the walk's UNDER rule against the contract's vectors
  (158 areas, 58 views) and a Python reference on 2 x (3000 random areas,
  3000 views, 300 multi-area sets): ~141,000 checks a seed, all equal; 13
  mutants (wrap inverted, shift off, exclusive edge, zmin ignored, count
  without wrap / from zmin+1, wide wrap valid, round not floor, no
  half-world rule, rows not clamped, x0 not wrapped, first area only) all
  caught. `r - l > 1` for `>= 1` is an equivalent mutant (a view exactly a
  world wide has `cols = n + 1`).
- Suite 2, the engine on a virtual clock: whole areas from EOX / LINZ /
  Custom with invariants (at most 2 source requests out, starts the pace
  apart, no start before the back-off / Retry-After, every post a tile of
  the area with the source's bytes, no request to any other host); each
  failure class (404 / 204 / 410, 500 x5, 503 x4, 429 + Retry-After,
  network, CORS, 401 / 403, HTML, empty, receiver 503 / 507 / 409),
  Pause (aborts what is out) / Resume / Cancel, the provider switched
  mid-run, a reload mid-run (the same tab goes on, the same `who`), the
  LINZ key never in a frame / route / state; 10 mutants caught.
- Suite 3, drawing (pixels read from screenshots - the canvas is tainted by
  the source's images): saved tile first, the source for a missing one and
  for one UNDER an area, offline the ancestor's right quarter enlarged, 7
  levels past it, past 404 gaps; the offline notice; 200 pan frames without
  a repeated receiver request; `saved:` rows (also in drive mode), a hostile
  name / attr escaped, an unusable `~n` set never requested, the token on
  every receiver tile request; 4 mutants caught.
- Suite 4, the panel with real clicks: the sentence and tip for each of the
  nine forbidden sources on every layer, 17 Custom URLs on their hosts, the
  gate by every other path (offStart, an injected descriptor, OFF_NO
  frozen, offSrcUrl); Save, the estimate, the limit, Show / Rename /
  Delete, two pages, Add file, layouts at 1700 / 1300 / a 260 px pane / a
  400 px phone, tips on every control, help mode, a crafted state with
  partial areas of forbidden sources.
- Suite 5, end to end on the real receiver (this branch with the
  receiver's first slice), plain and with an API token: save a view (974
  tiles), a second page follows the progress ("being saved", no Resume),
  Pause / Resume, a reload mid-save goes on, done = total = tiles; offline
  the saved tiles show and enlarge at zoom 19, the notice; a fresh browser
  profile (OpenStreetMap, no internet) finds and shows the saved set, phone
  width, drive mode; a copied MBTiles file, an uploaded one and a vector
  one (its why); rename; delete (the files go).
- Suite 6, the receiver's routes and commands against sections 3 - 5 and
  the fine rules (41 checks with a token). One difference found and
  reported: a file set's `bytes` was 0 (fixed by the receiver's author;
  suite 5 checks it).
- Suite 7: main's page on the new receiver (no errors), and this page on
  the receiver built from main (suite 0: no Offline maps tool, no errors).

**Tests of fix round 1** (2026-12-16; the review's own scripts were run on
the page before the round - each showed its defect - and on this one):
- The gate (`g_gate`): a seeded generator of spellings of the forbidden
  hosts and of allowed ones (backslashes, `%2E`, `%6f`, U+3002, fullwidth
  letters, a tab, userinfo, a trailing dot, case, `{s}` / `{key}`
  completing a host) plus the review's 14 cases; over the request log of
  every case: no Fetch / XHR to a forbidden host, and Save offered exactly
  when the host the browser's own `<img>` went to is allowed (38 refused,
  18 offered, 10 with tiles stored); a 302 to OpenStreetMap (with and
  without CORS headers) is not followed and stops the run; a key that
  completes a forbidden host mid-run stops it. Mutants caught: the old
  regex gate, the gate only at Save, no `redirect: 'manual'`.
- Suite 2 (engine) gained the per-tile rules: 400 / 500 / 408 bad tiles
  (1 and 3 of them) - asked once (400) or 3 times, set aside, never a
  no-tile mark, the run done within the stated bound, Resume asks them
  once more; 503 x4 sets one tile aside; a stalled source: "did not
  answer within 30 s" at 30,000 ms virtual, then paused after 5; a CORS
  failure stops without any `no-cors` request. 18 mutants caught (among
  them strikes 99 / 4, 400 retried, a tile's wait holding every start, a
  tile's retries counted in a row, an aside tile marked no-tile, no 30 s
  limit, a 60 s one).
- Suite 8 (`s8_fix1`, the panel against the model): 20 presses of 150 ms
  on Pause / Resume all act, the same element throughout; focus stays on
  Pause and on a row's Rename for 10 / 6 s of progress; Tab order during a
  run; fold / close by Enter and Space; focus back on Rename after the
  dialog (Enter and Esc); the offline notice fully readable with the panel
  open at 1700, a 525 and a 260 px pane, a phone and drive mode, and its
  "saved map is under Layers → Base map"; HTML in every field of a crafted
  state; the limit at Resume and LINZ's limits in its tip; Custom names
  (userinfo, port, `{key}` or the key in the host); a `saved:` layer
  shown leaves the run going; Resume at once after one's own Cancel; a
  double click on Save makes one area; the "saved" tag beside a truncated
  name; the token entered resumes; receiver tile requests while a save is
  viewed (at most 8 a second; none while paused with every back-off
  expired; the bucket mutant caught - the done gate's mutant is not
  distinguishable there: the back-offs already hold the few 404 tiles of
  a view); every maptiles request with the header; free space less the
  reserve; an upload's Cancel; purged ImageBitmaps closed; a file set
  named like a built-in layer kept apart; the "Map source…" button; area
  labels clear of the column.
- Suite 9 (`s9_twins`, real receiver, a copy of the page with Custom's pace
  at 100 ms): a `window.open` copy of a saving tab takes a new `who`, does
  not resume, its list says "being saved"; started anyway it gets the
  receiver's 409 sentence; over the tile server's own log of both tabs at
  most 2 requests in flight and no two starts closer than the pace; a
  reload keeps each tab's `who`; a second tab saving another area of the
  source is paused by the 409 and saves once the first has cancelled.
- Suites 5 and 6 run on the receiver of the fix round (the header's 403,
  one `who` per set), plain and with a token.
- The test browsers run with Chromium's private / local network access
  checks off: a mutant page is answered through DevTools and has no
  address space, so those checks refused its loopback requests.

Fixed in round 1 (seen in the review's screenshots): the offline notice
sat top centre and, with the panel open in a narrow pane, partly under the
panel; it now moves into the top-left column whenever a panel is open
there.

## 9. Vector maps (OpenStreetMap, drawn by MapLibre GL) - contract

Started 2026-12-16 (the user's decision: MapLibre GL in the page, regions /
cities / states / countries downloaded with a few presses, the page rule
"no map library" relaxed to licence-compatible vendored libraries). This
section is the contract between the receiver and the page for it, like
sections 1 - 6; sections 10 - 12 are the sides' notes. Everything of
sections 1 - 6 holds unless this section says otherwise.

### 9.1 What it is

- A **vector set** is a set whose tiles are Mapbox Vector Tiles: MBTiles
  `format` = `pbf`, each tile gzip-compressed (the MBTiles 1.3 rule). The
  page draws it with a vendored MapLibre GL JS on a canvas of its own under
  the map's canvas; the page's own map code stays what moves the map and
  draws everything else.
- One schema: **Shortbread** (shortbread-tiles.org, CC0). The managed set
  is `osm.shortbread`, name `OpenStreetMap (vector)`, attr
  `© OpenStreetMap contributors`.
- **The source** is the VersaTiles planet file (`osm-vector` in
  `https://download.versatiles.org/catalog.json`): one 66 GB file read by
  HTTP Range requests from the browser - the host is made for it ("permissive
  CORS so browser fetch() works cross-origin"; "If you only need tiles for a
  specific region ... you can use VersaTiles to download them"; "Please use
  this download service only to download these files"), data "© OpenStreetMap
  Contributors, available under ODbL", commercial use welcome. Zoom 0 - 14,
  tiles and indexes Brotli-compressed, a new file every few months (the
  catalog names dated files; the newest four stay). Research record with
  the quotes and the live checks: the job's `VEC_RESEARCH_DATA.md`; the
  facts the code relies on are repeated in section 11.
  Not usable from a browser, found the same day: the Protomaps daily builds
  (CORS only for their own sites), OpenFreeMap (its terms ask for a
  User-Agent a page can't send; 50 MB a download), vector.openstreetmap.org
  ("Bulk downloading is prohibited"). Never add those as sources.
- **The browser fetches, the receiver only stores** - as in section 1. The
  page reads the source's indexes, fetches byte ranges, turns each tile from
  Brotli into gzip and posts batches.
- A vector **file set**: an MBTiles file with `format` = `pbf` whose
  `json` metadata names the Shortbread layers (`vector_layers` ids contain
  `streets`, `ocean` and `place_labels`) is usable (`schema` =
  `shortbread`); any other vector file stays "not usable" with a `why`
  that names the schema this page can draw. Geofabrik's per-region
  "shortbread" MBTiles are such files (tested with the real Liechtenstein
  file, whose database is UTF-16le: section 10; and on 2026-12-18 the
  Berlin file, 49 MB, 1,207 tiles, its largest tile 365 kB as stored and
  707 kB inflated, added through the page's Add file in 2.3 s and drawn
  with no tile refused; that day California's was 854 MB, New Zealand's
  6.6 GB, and Germany as a whole had none); the file's text is read
  as UTF-8 whatever the database's encoding. A file set whose own `name`
  is empty or only its schema's or format's name (every Geofabrik file
  says "Shortbread") is listed under its file name without `.mbtiles`.
- Not in this version: terrain / hillshade, updating a saved area to a
  newer source file (delete it, download again), PMTiles / .versatiles
  files as file sets, a font shipped with the software (labels use the
  device's own fonts).

### 9.2 Tiles of a vector set

- Stored bytes: a gzip stream of an MVT (the receiver tests the first
  bytes `1f 8b 08`: gzip with deflate). `POST` (single or batch) to a `pbf`
  set takes nothing else (415), and a raster set takes no gzip (415, as
  before).
- `GET /maptiles/<set>/<z>/<x>/<y>` of a `pbf` set: `Content-Type:
  application/x-protobuf`; `Content-Encoding: gzip` when the stored bytes
  start `1f 8b` (a file set may hold plain MVT: then no such header). Every
  other header as in section 5.
- `OFFMAP_MAX_TILE_BYTES` (2 MiB, of the stored gzip bytes) holds.

### 9.3 Areas made of cells

A country's bounding box is no use (New Zealand's is 358 degrees wide), so
an area can be a list of quadtree **cells** instead of one rectangle:

`{"z":14,"zmin":0,"cells":[[c,x,y],...]}` - each cell a tile address with
`zmin <= c <= z`, `0 <= x, y < 2^c`; 1 .. `OFFMAP_MAX_CELLS` (512) cells; no
cell equal to, inside or containing another; sorted by `c`, then `y`, then
`x` (ascending, numeric). The receiver refuses a list that breaks any of
this (so equal areas have equal lists).

- **Coverage** (integers only): tile `(L, x, y)` with `zmin <= L <= z` is in
  the area iff for some cell `(c, cx, cy)`: `L >= c` and
  `(x >> (L - c), y >> (L - c)) == (cx, cy)`, or `L < c` and
  `(cx >> (c - L), cy >> (c - L)) == (x, y)`. In words: a cell, everything
  under it down to `z`, and its ancestors up to `zmin`.
- **Count**: the number of distinct such tiles (ancestors shared by cells
  count once).
- A rectangle area (section 2) stays what it was and is allowed in any set;
  a cells area is allowed in any set too (the page makes them only for
  vector sets).
- Limits: `OFFMAP_MAX_VECTOR_AREA_TILES` for an area of a `pbf` set (at
  least 2,000,000; the receiver's author sets it from measurements of
  `OFFMAP_ADD`, the missing scan and a deletion at that size, and says so in
  section 10), `OFFMAP_MAX_AREA_TILES` (100000) for an area of a raster set,
  whatever its kind. Both go to the page in the state
  (`max_vector_area_tiles`, `max_cells`, `max_batch_bytes`).
- Deleting an area deletes the tiles no other area of the set covers - the
  same rule, now with both kinds of area.

### 9.4 State and commands (additions)

- A set: `"fmt":"pbf"`, `"schema":"shortbread"` (`""` for a raster set and
  for a vector file this page can't draw, which is `usable: false`).
  `"counting": true` while the set's `done` / `tiles` are still being
  counted (absent otherwise): only for a file opened without a counts row
  that passes - after an unclean stop, an edit by another program, an
  upload - never for a set just made. The numbers are then too low, never
  too high (for files with whole-number keys: section 10), and the page
  shows "counting" in place of a percentage; tiles are served and the
  missing answers are exact meanwhile. A set whose count or whose
  collection after a deletion cannot finish is listed `usable: false` with
  `why` = "damaged: ..." and can still be deleted; a managed file whose
  tables are not as this receiver makes them is `usable: false` with "it
  is not a saved-areas file as this receiver makes them: ...", and an
  upload of one is refused (415).
- An area: `"cells": n` (0 = a rectangle area), `"src"` and `"date"` (text,
  at most 100 / 10 characters: the source file the area is downloaded from,
  e.g. `osm-vector.20261027.versatiles`, and its data date `2026-10-27`;
  `""` when not given). For a cells area `x0, y0, x1, y1` are the smallest
  column range and row range at `z` that hold every cell (not wrapping: the
  whole width when the cells lie on both sides of the antimeridian); the
  page takes anything exact from the cells themselves.
- `OFFMAP_ADD`: `set` may carry `"fmt":"pbf"`, `"schema":"shortbread"` and
  `"json"` (the source's `vector_layers` JSON text, at most 64 kB, stored as
  the MBTiles `json` metadata row that the spec asks of a `pbf` file); they
  count only when the set's file is made. `area` is either the six numbers
  of section 2 or `{"name","z","zmin","cells":[...]}`, plus optional `"src"`
  and `"date"`. Refused in addition: a bad cell list, more tiles than the
  set's kind allows, `fmt` other than `pbf` or absent, a `pbf` area for a
  raster set's file or the other way round (the set's kind is its file's).
- A vector set's file also gets `attribution` = `© OpenStreetMap
  contributors (ODbL, https://www.openstreetmap.org/copyright)` when the
  page's `attr` is the plain credit - the notice a copy of the file must
  carry. The state's `attr` of the set is what the file holds (this long
  form); the page's credit for a Shortbread set is its own text (9.7).

### 9.5 HTTP (additions; every rule of section 5 holds for them)

- `GET /maptiles_area/<set>?area=<id>` ->
  `{"id":3,"z":14,"zmin":0,"cells":[[c,x,y],...]}` (a rectangle area:
  `"cells":[]` and its `x0 .. y1`). 404 no such set / area.
- `GET /maptiles_missing/<set>?area=<id>&who=<who>&z=<L>&bx=<n>&by=<n>` (the
  three new parameters together; without them the route answers as before):
  the tiles of level `L` with `x >> 8 == bx` and `y >> 8 == by` (one
  256 x 256 block, the source file's unit) that are in the area and that the
  set does not hold ->
  `{"total":T,"done":D,"z":L,"bx":bx,"by":by,"n":<how many>,"bits":"<base64
  of 8192 bytes>"}`; tile `(x, y)` is bit `i = (y & 255) * 256 + (x & 255)`,
  byte `i >> 3`, mask `1 << (i & 7)`. The `who` rule and the 409 as before.
  400: `L` outside the area's `zmin .. z`, or `bx` / `by` outside the level.
- `POST /maptiles_batch/<set>?area=<id>&who=<who>` - many tiles in one
  request. Body: records one after the other, each `z` (1 byte), `x`, `y`,
  `len` (4 bytes each, big-endian), then `len` bytes; `len` 0 = the no-tile
  mark. At most 4096 records and `OFFMAP_MAX_BATCH_BYTES` (16 MiB) a body
  (`Content-Length` required; 413 from it alone). All of it is stored in
  one transaction, or nothing: 204 when committed. Refused, with the
  record's number in the sentence: 400 malformed / a record cut short, 409
  a tile not in the area (or another `who` is saving), 413 a tile over
  `max_tile_bytes`, 415 bytes of the wrong kind for the set, 404, 403 (a
  file set), 507, 503. The reserve counts the whole body (Fine rule 12).
  Allowed for raster sets too.
- `GET /vendor/<path>` - the vendored libraries (section 9.6): a file under
  the cwd-relative folder `web_vendor/`. The path: 1 - 4 segments of
  `[A-Za-z0-9][A-Za-z0-9._@-]{0,63}` (the `@` for `base@2x.png`), the last
  ending `.js`, `.mjs`, `.css`, `.json`, `.png` or `.txt` (anything else, a
  `%`, a `..`: 404 without looking at the disk). Behind the Host check like the page itself; no token, no
  `X-Kraken-Offmap` (a `<script>` and a worker can't send them, and the
  files are public code). `Content-Type` by extension, `nosniff`,
  `Cache-Control: no-cache` with an `ETag` (size + time) and 304; a query
  string is ignored. A regular file only (no directory, no symbolic link
  out of the folder), at most 8 MiB.

### 9.6 Vendored libraries (licence rule: `docs/dev/licensing.md`)

`kraken_doa_v2/web_vendor/` (2.3 MB; served as `/vendor/`; in the Dockerfile
`COPY`, `docker/entrypoint.sh` `link_files`, `.dockerignore`, the Windows
package), each folder with its `LICENSE` texts, every one with a row and
its text in `THIRD_PARTY_NOTICES.md` and in `scripts/collect-licenses.sh`:

| Folder | What | Licence |
|---|---|---|
| `maplibre/` | MapLibre GL JS 5.24.2: `maplibre-gl-csp.js`, `maplibre-gl-csp-worker.js` (the worker by URL, not from a blob); not its CSS (no MapLibre control is shown, the page sizes the box itself, 5.24.2 does not check for it) | BSD-3-Clause; bundles BSD-2 / BSD-3 / ISC / MIT / 0BSD code (18 packages, each with its notice) and code copied from 9 other projects (ISC / BSD-3 / Apache-2.0 / MIT, each with its notice: `THIRD_PARTY_NOTICES.md` S1 - S9) |
| `rtl-text/` | mapbox-gl-rtl-text 0.3.0: `mapbox-gl-rtl-text.js` - MapLibre's plugin for right-to-left scripts (Hebrew and Arabic labels in reading order, Arabic letters joined); given to MapLibre by address, loaded by its worker when such a label is met | BSD-2-Clause; contains ICU code (Unicode licence, text in its `LICENSE.md`) |
| `versatiles-style/` | VersaTiles Style 9.1.3 (release files of github.com/versatiles-org/versatiles-style): the in-browser style generator, and the sprite sheet the styles used here name (`base`; the release's `extras` and `icons` are left out) | code MIT (c) 2023-2026 yetzt, Michael Kreil; "Iconsets and Rendered Spritemaps: CC0 1.0 Universal" |
| `brotli/` | `decode.js` of github.com/google/brotli (`js/`), an ES module exporting `BrotliDecode` | MIT (c) the Brotli Authors / Google |

Read from the LICENSE files on 2026-12-16. What a vendored file is, where
it came from (URL, version, date, sha256) and what was changed in it (best:
nothing) is written in a `README.md` in its folder.

5.24.2, not 6.x: 6 needs WebGL2 and a 2023 browser; 5 also runs on WebGL1
and older phones. No glyph files: a style without `glyphs` draws its text
with the device's own fonts (MapLibre >= 5.11); the sprite comes from
`/vendor/`. Nothing is
loaded from any other host, ever; the library is loaded only when a vector
set is first shown.
A library is added only if its licence and that of everything bundled in
it is BSD / MIT / ISC / Apache-2.0 / 0BSD / CC0 / Unicode, read from its
LICENSE files (the npm field was wrong for three of MapLibre's
dependencies) - never GPL / AGPL / LGPL / MPL, never a "non-commercial"
or CC-BY-NC design.

### 9.7 The page: showing a vector set

- A usable vector set is a row of Layers -> Base map ("OpenStreetMap
  (vector)", marked saved), light and dark (two styles of the same tiles;
  how the choice is offered is the page's). Picking it: MapLibre draws the
  base map under the page's canvas, which then paints no tiles and no
  background of its own; every overlay, gesture, the rings, the scale and
  the credit stay the page's. MapLibre is not interactive (no handlers, no
  controls, no attribution control, no animation: `fadeDuration` 0).
- In step: at every draw of the page's map, MapLibre's centre and zoom are
  set from the page's (`MapLibre zoom = page zoom - 1`; both Web Mercator)
  - a point of the map must be at the same pixel in both, at any size,
  pixel ratio, in drive mode, the phone layout and after a resize.
- Tiles come only from this receiver (`/maptiles/<set>/...` with the
  header and the token): a tile the set does not hold is simply not there
  (MapLibre shows the ancestor it has, else the background); so is a tile
  larger than the page's limit once inflated (a hostile file). Zoomed in
  past 14 the tiles are drawn enlarged (vector: still sharp). Labels in
  right-to-left scripts are drawn in reading order (MapLibre's plugin,
  vendored).
- No WebGL (or the library fails to start): the row says so and the map
  stays on the layer it had; picked again, it tries again (no WebGL: not in
  this page). The library loads when the layer is first shown, not with the
  page. Starts of the vector map count until the map has drawn its view
  and stayed up 10 s: when the two starts before a page load both ended
  without that (the page crashed or froze, or the browser ended while it
  drew), that load does not draw the stored vector set - it shows and
  stores the layer of before and says so. A layer picked is always drawn.
- Colours (the user's call, 2026-12-20: "Vector Style controls both online
  Vector, and offline saved Vector"): Layers -> Base map -> "Vector Style"
  (Auto / Light / Dark; always shown, per browser) decides the colours of
  every vector map - the online layer (one row, Vector; no Vector dark row)
  and a saved set, picked as its row or drawn by itself. Auto is light,
  dark at Night in drive mode, and dark for a saved map drawn in place of
  the provider's Dark layer. A change switches the colours in place - the
  view and the chosen layer stay, no frame of the grid - and for the online
  layer it starts "does not answer" afresh, as picking another layer does
  (a pause the server asked for stays). A stored layer `vt:dark` (the row
  of before) reads as Vector with Dark.
- Used without being picked (the user's outcome, 2026-12-18: "If an
  offline map is available for the region we're viewing, it should
  automatically use that offline map"; it holds with default settings). The
  layer chosen in Layers stays the user's choice and is never changed by
  this; what is drawn can be a saved map:
  - the chosen layer is an online street map (layer key `street` or `dark`,
    not the Custom source; or the online vector map, Vector, with any
    provider) and a usable Shortbread vector set holds every
    tile of the view: that set is drawn and the source is not asked for
    this view. Zoomed in past the area's own detail this holds only when
    that detail is 14 (the schema's full detail). Layers -> Base map ->
    "Use saved maps" (per browser, on by default) turns this rule off.
  - the chosen online layer's source does not answer - any layer, imagery
    and Custom too: the saved map that holds most of the view is drawn in
    place of the grid (the layer's own saved areas first, then vector sets,
    then raster file sets). The switch does not turn this off. When this
    happens while the online map has something drawn, that map, holes and
    all, stays until the saved map has drawn the view (10 s at most): no
    frame of the grid or of an empty map. The online vector map (Vector)
    with no saved map holding part of the view: the provider's Street (its
    Dark, when it has one and Vector's colours are dark) is drawn instead
    of the grid, from its
    own source under its own rules (a keyed provider's Street is asked with
    the user's key); the chosen layer stays Vector and the way back is by
    itself. For the Vector layers' server "does not answer" is the same
    idea with its own measures (map.md "Online vector map"): a request is
    unanswered when its connection fails or no byte comes for its time
    limit - an answer still arriving, however slowly, is never cut - and a
    second request (for the style address) got none either; or the view
    has nothing drawn from the server and nothing usable came for 30 s.
    "Drawn" is what is on screen: after a zoom step the other level's
    tiles drawn in their place count. A failed or late tile is a hole in
    the map, asked again at its own pace, never a reason to replace the
    layer. From the moment the server is known not to answer it is asked
    only by the looks - after 3 s, doubling to 60 s - and an answered
    look asks everything the view needs at once; a lost connection is no
    pause and stores nothing. A server that asks for a pause (429 / 503,
    an hour at most) is left alone for it: the row says "busy" while the
    view lacks tiles, and a click on the row asks one request. A pause of
    more than 15 s with tiles missing replaces the layer like a server
    that does not answer; a view that is whole stays. A pause the page
    only guesses (four different requests failing unreadably while the
    check is answered: a server whose error answers carry no CORS
    headers) is 30 s, single and not stored, and after any pause only
    what the view needs now is asked. A file such a server does not have
    is asked again once a minute - an unreadable 404 can't be told from
    a failed connection. Street takes the place of a partly drawn Vector
    map only after 15 s, and Vector's picture stays until Street has
    drawn: no frame of the grid. While those 15 s run the badge says "No
    internet" with the reason in its tip, as for any source that does not
    answer; with Street drawn it says "Online map" (measured: 15 s after
    a cut and after an hour's pause, 2.5 s of it in a 3 s cut). Only the
    style address redirecting makes
    the layer one that can't be used (never followed); a redirected tile,
    font or sprite file is a failed file, asked once.
    "Does not answer" belongs to the chosen source (provider, layer, key or
    Custom URL - another one picked is asked afresh) and means: no tile of
    the view drawn from it and at least one failed, nothing loaded for
    30 s; or some tiles failed and one check request for a failed tile did
    not reach the source at all. One missing tile among loaded ones (a
    source at the edge of its data) is not it. It ends only when a tile of
    the source loads as an image: one tile is asked 15 s after, doubling to
    5 min - another tile of the view each time (one tile the source does
    not have must not keep the saved map) - and an HTTP error (a refused
    key, a quota, a hotspot's sign-in page) keeps the saved map, without a
    frame of anything else. When that
    tile loads, the saved map stays while the view's own tiles are asked
    once: none fails - the online map is drawn; none loads - still not
    answering; some of each - the check request decides (answered: the
    online map, and the tiles failing then are not checked again for
    5 min; a tile that starts failing later may be - at most one check a
    minute per source, so an outage right after an answered check shows
    up to a minute later). No request to a map
    source carries no-cache headers (the check and the one tile are
    ordinary requests in the default cache mode: the OSM tile policy).
  - imagery, topo and Custom layers are not replaced while their source
    answers: they are a different kind of map.
  - only a complete area holds a view: one still downloading, paused or
    broken off holds nothing (its street-level tiles come last) - except,
    with the source not answering, as the last resort when no complete
    area of any set holds part of the view and it has a tile.
  A view partly outside the saved area gets the online map while the source
  answers; the change at the area's edge is one switch, made when the saved
  map has drawn the view (the online map stays until then). With the online
  vector map chosen the way back is the same: the saved map stays until the
  online one has drawn the view - but only while it still holds part of
  the view; when it holds none (Home, a search result, a long drag) the
  online map is shown at once, as it loads. That map's own rules - its server, what of
  a style is accepted, 429 and Retry-After, no saving from its server - are
  in map.md "Online vector map". The badge says
  "Offline map" with the reason, and it names the map on the screen: it
  goes from "Online map" to "Offline map" with nothing between while the
  saved map is made ready, and back to "Online map" at the frame the saved
  map gives way. The credit is the drawn map's; Save this
  view keeps acting on the chosen layer. A view last drawn this way asks
  the source nothing at the next page load (a per-browser mark, the list
  wait; a source remembered as not answering is remembered for that source
  only - another one chosen at the next load is asked). A set the crash guard tripped on is not used this way in that
  browser until the user picks it once and it survives, or its content
  changes; its row in Layers says so meanwhile. Only a load that ended
  without notice counts for the guard: a start still pending in another
  open tab (a slow receiver, a server that does not answer), a reload or
  a closed tab never does - also when several tabs end in the same
  instant. One case can't be told from a freeze and counts: a tab closed
  while the page's thread is busy (a slow device in the map's first
  second or two - measured with the processor slowed 8 times) is ended by
  the browser before the page can give notice; two of those with no good
  load between them trip the guard, and picking the row puts it right.
  The online vector map has the same guard, and
  its trip also lasts until its row is picked. A map library that failed
  to load is asked for again by itself. The page side: section 11.
- Credit: `© OpenStreetMap contributors` linking to
  `https://www.openstreetmap.org/copyright`, with the data date; offline
  the link can't open, so its tip names the licence (ODbL) and the address.
  It stays on the screen in every layout (a file set's own credit is cut
  short, whole in its tip).
- Whatever reads the base map's pixels or tiles elsewhere in the page (an
  export, a snapshot) must be found and made to work or be said not to.

### 9.8 The page: downloading a place

In the Offline maps panel, a part **Download a map** (always offered: it
does not depend on the base map shown):

1. **What**: the view (a rectangle area), or a place found by name - the
   search asks the geocoder (Nominatim: only on Enter / the button, never
   while typing, at most one request a second, results cached for the
   session, `polygon_geojson=1&polygon_threshold=0.01`) and lists the
   results with what they are (country, state, city ...); picking one
   shows its outline on the map. A place made of parts far from each other
   (France, New Zealand) lists the parts (largest first, each with its
   size) with a tick each. A result without an outline (a point): its
   bounding box, said so.
2. **Detail**: the deepest zoom (14 = everything; lower = smaller), each
   choice with its tile count and size - exact from the source's indexes
   where that is few requests, else the source's own size index, said to be
   an estimate.
3. **Download**: the area is made (`OFFMAP_ADD` with cells, `src`,
   `date`), then filled block by block; progress, Pause / Resume, Cancel,
   and Resume after a reload or another day, as for raster areas. More
   than the free space less the reserve, or than the tile limit: not
   offered, the reason said.

- **Cells from an outline**: at the largest zoom `c <= z` for which the
  tiles of zoom `c` that the outline touches (inside it or crossed by its
  edge - none left out), merged (four siblings all present -> their parent,
  repeated), are at most `max_cells`: those merged cells. An outline's
  edges are straight lines in Web Mercator tile coordinates; only its
  outer rings count (a hole is filled). Latitudes are cut to the Web
  Mercator limit. The antimeridian: an edge whose two ends are more than
  180 degrees of longitude apart is taken the short way, across it (walking
  the ring, each next longitude is the value nearest the previous one, plus
  or minus 360) - unless both ends lie on the +-180 meridian (an edge along
  the map's edge: Antarctica, a ring around the world). A ring that then
  reaches past +-180 also covers its copy shifted by 360 degrees (a tile's
  column is taken modulo the level's width; cells are absolute). A ring
  already split at the antimeridian (Nominatim's answers) is unchanged by
  this.
  A ring whose walk ends 360 degrees of longitude from where it began (it
  runs around a pole and has no edge along +-180) is not a closed area on
  this map: the page does not make cells from it and says so.
- **The engine**: the source file's header and block index once (cached for
  the session with the file's `ETag`); per block the receiver's missing
  bits, then the block's tile index, then the wanted tiles' byte ranges
  sorted by offset, joined where the gap is under 256 kB, cut into requests
  of at most 8 MB; each tile Brotli-decoded, checked to be a tile (it
  decodes; not empty), gzip'd, posted in batches. A tile the index does
  not have (length 0) is posted as the no-tile mark. At most 2 requests to
  the source at a time; 429 / 503 / network failures as in section 6 (the
  `Retry-After`, 2 s doubling, pause after 5 in a row). A range request
  carries only `Range` (a CORS-safelisted header: no preflight - with
  `If-Match` and `cache: 'no-store'` Chromium sent one OPTIONS per range,
  measured 2026-12-16); every 206 is checked instead: its `ETag` and the
  total in its `Content-Range` must be those of the file as it was opened,
  else the file was replaced: the body is dropped unread, the run pauses
  and says so, and Resume carries on from the changed file (a 412 means
  the same). Two tags are compared without a `W/`; a tag readable on one
  side only does not count, so the total decides then, as it does when no
  tag is readable at all (section 12.4). The same gate as section 6 on every request
  (the parsed host, `redirect: 'manual'`); one run per set (`who`).
- **Which file**: the catalog's `latest` gives the newest map's date and
  an undated address that is overwritten when a new map comes out; the
  page uses the entry of `versions` with that date
  (`osm-vector.<date>.versatiles`), kept in the area (`src`); a resume
  uses the area's own file while the catalog still lists it, else says the
  source has a newer map and offers to delete and download again.
- **Settings** (Setup Settings -> Map, per browser like the provider
  setup): the catalog address (default
  `https://download.versatiles.org/catalog.json`; a `.versatiles` address
  works too) and the geocoder address (default Nominatim's) - both
  changeable without a new version of the software, which Nominatim's
  policy asks for. A source other than the default is the user's own
  choice, like a Custom tile URL (the gate's forbidden hosts still hold).
- Courtesy: the default source is run by one person. Nothing is fetched
  that is not stored (no speculative ranges beyond the 256 kB joins), a
  download is only ever started by the user, and tests against the real
  host stay small (section 12).

### 9.9 Rules for both sides

- The receiver never fetches from the source; it never Brotli-decodes or
  parses a tile (it checks the gzip signature and the size).
- A tile is in the store exactly as posted; the page never posts a tile it
  did not check.
- New routes follow section 5's order of checks (the header, Host /
  Origin, the token) - except `/vendor/`, as said.
- Older page / older receiver: a page shows the vector row only for a
  usable set with `schema` it knows; a receiver that does not send
  `max_cells` gets no Download part.

## 10. Vector maps: receiver notes

Section 9 as built in `src/offline_maps.cpp`; section 7 still holds for
everything said there (threads, `done`, deleting, the journal, the first
look, the reserve).

**A set's kind.** A managed set is `pbf` when it is made with `fmt:"pbf"`
(its file's `format` row says `pbf`); a file set is `pbf` when its
`format` is `pbf`, `mvt`, `application/x-protobuf` or
`application/vnd.mapbox-vector-tile`. A vector file set is usable only with
the Shortbread schema: the `json` row is read (at most 1 MiB of UTF-8; a
TEXT value as text, so SQLite converts a UTF-16 file's row to UTF-8 - its
size in the file is bounded first, at 2 MiB, then its UTF-8 length; a BLOB
value as its bytes, taken as UTF-8; a NUL or bad UTF-8 is just text) and
scanned without building a tree (no
recursion, depth at most 64, `\uXXXX` decoded); the schema is Shortbread
when the top-level `vector_layers` holds objects whose `id`s include
`streets`, `ocean` and `place_labels`. No json row, a row that is not JSON
or nests deeper, another layer list: listed, `usable: false`, the reason
naming Shortbread. A file without `format` whose first tile is gzip is not
taken for a raster set (not usable).
A file set whose `name` is empty or only says its schema or its format
(case folded: "Shortbread" in every Geofabrik file, "png", "pbf") is named
by its file name without `.mbtiles`, so two regional files are told apart.
Tested with a real file: Geofabrik's Liechtenstein Shortbread download
(`liechtenstein-shortbread-1.0.mbtiles`, 6,557,696 bytes, downloaded
2026-12-18; text encoding UTF-16le; format `pbf`, zoom 0 - 14, 196 gzip
tiles, a `json` row of 4,209 characters, name "Shortbread"). Uploaded and
placed by hand it is listed usable, `schema` `shortbread`, named
"liechtenstein-shortbread-1.0", and all 196 tiles are served byte for
byte; the placed file stays unchanged. Before this the `json` row was read
as a blob, i.e. as UTF-16 bytes, and the file was refused ("not valid
JSON"). Synthetic UTF-16le and UTF-16be files (a raster and a vector set,
a name with accents, CJK and a character outside the BMP, a `json` row
over the bound, a BLOB `json` row) are listed right or refused with the
reason. An unpaired surrogate is not dropped by SQLite: its UTF-16 to
UTF-8 conversion joins a lone high surrogate with the next code unit into
one (valid) character, so such a name shows a character its writer did
not mean, and a `json` row loses the quote after it and is refused as not
valid JSON; the state message stays valid UTF-8 and JSON (checked with
`JSON.parse`).

**Tiles.** A `pbf` set takes a tile only if it starts `1f 8b 08` (single
posts and batches; else 415), a raster set only PNG / JPEG / WebP (a gzip
blob: 415, and a raster set never serves one: 404). A vector tile is served
as stored with `Content-Type: application/x-protobuf` and
`Content-Encoding: gzip` when its bytes start `1f 8b` (a file set's
non-gzip tiles go out without it), with section 5's headers. uWS's
`end()` writes the length of the bytes given and compresses no HTTP body,
so nothing is compressed twice. The receiver never inflates a tile.

**Areas made of cells.** `kraken_areas` has three more columns, `cells`
(the list as text `[[c,x,y],...]`), `src`, `date` (`TEXT NOT NULL DEFAULT
''`; a file made before them gets them with `ALTER TABLE` at its first
read-write open, in one transaction). `x0 .. y1` hold the cells' box at `z`
(section 9.4), so an older receiver still reads the row (as that box).
Loading a row: the text is parsed strictly (at most 512 cells, 20,000
bytes), checked as `OFFMAP_ADD` checks it, and its box must equal the
stored `x0 .. y1`; a row that fails makes the file "damaged" (not usable,
said why), as a bad rectangle row did.
In memory a cells area is a `Cover`: per level `zmin .. z` its disjoint
rectangles (each cell's subtree at that level, plus each ancestor once), a
hash set of the cells and one of the cells and their ancestors. Building it
for 512 cells at z 14 takes well under a millisecond (OFFMAP_ADD of the
1.92 M-tile area below: 0.08 s in all, the count included). "Is this tile
in the area" is one hash lookup (a cell or an ancestor) plus at most
`L - zmin` lookups (under a cell), only at levels that have cells: a few
hundred nanoseconds, done once per posted tile per area. Everything that
walks an area (count, missing scan, deletion) walks the level rectangles
through the same code as a rectangle area. The total is counted, not
enumerated (each shared ancestor once).
A count or key walk over a rectangle at a level goes by column (`tile_column
= x AND tile_row BETWEEN ..`, the primary key's order) when it is at most
4096 columns wide and its height at least a quarter of the level, else by
one range over the level; both use the index.

**`done` at 2 M tiles.** Counted once when the area is added (one area of
1.92 M held tiles: 0.08 s here); at a file's open taken from its counts row,
or counted in slices after the open when there is no row that passes (below);
then +1 per key a commit made new. A broadcast only formats the model;
nothing walks the file for it. A set the receiver has just made is known to
be empty: it is never counted and never says `counting`.

**Counting at open (64 areas x 2 M tiles).** A set may hold 64 areas of
2,000,000 tiles each, and counting all of them at open took 13 s here and
failed outright on a 5x slower machine (one 30 s deadline: "can't open it
for writing: interrupted"). So opening never counts:
- A clean stop writes, as the file's last change, the metadata row
  `kraken_counts` = `1 <change counter> <tiles> <id>:<done>:<total> ...`
  for each set whose counts are complete, after the checkpoint and the
  switch back to `journal_mode=DELETE`. The change counter is the one in
  the file header (offset 24), which SQLite raises by one with every
  transaction committed in that mode. The row names the value its own
  commit leaves, and the row is taken out again if the header then says
  otherwise.
- The open reads the row (the header read before SQLite opens the file; a
  `-wal` or `-journal` beside it means "changed") and takes it if the
  counter matches, the areas are the same ids in the same order with the
  same totals, and every `done` lies in 0 .. total. The open then deletes
  the row in its own commit before anything else is written. The
  invariant: **the row exists only while nothing changed after it**, so a
  SIGKILL after an open always leads to a count, and so does a file edited
  by another program while the receiver was stopped (its commit raised the
  counter). A copy of the file put back while the receiver is stopped
  brings its own row, which matches that copy.
- Without a row that passes, the set opens at once (usable, tiles served,
  listed with the others in folder order). Its `done` and `tiles` start
  at 0, and the writer counts between its jobs, in slices of about 20 ms,
  each slice for the set with the smallest file among those still counting
  (the least left first: a small set waits at most one slice behind a big
  one, and a set is counted only once, so none waits for ever):
  each area by level, by rectangle of `level_rects`, by 64-column chunks,
  then the set's `tiles` in steps of 20,000 keys in key order (`LIMIT 1
  OFFSET 20000` from the cursor, then a `COUNT(*)` of the rest). The count
  cursor is in the model. A key a commit makes new adds to an area's
  `done` only if the area's count has passed that key, and the same holds
  for `tiles` and a removed tile. A part not counted yet is counted later,
  once. So `done` never exceeds the true value and ends exactly at it.
  Every slice does one step at least, however late it starts.
- Every walk ends, whatever the file holds. The tiles walk's cursor must
  strictly increase and be three whole numbers (`sqlite3_column_type`), and
  the running `tiles` may not pass the file's size in bytes (with its
  `-wal`: no row takes less than a byte); the deletion's walks (below) check
  every key they read the same way against their own cursor and rectangle.
  A walk that breaks one of these sets the set aside at once.
- A slice that fails (a SQLite error, interrupted) is tried again after
  0.5 s, then 1, 2 and 4 s (warned, throttled); the set's other work and the
  other sets go on meanwhile, and the writer sleeps when nothing else is to
  be done. The fifth failure in a row sets the set aside: its connection is
  closed, its queued collections dropped, and it is listed `usable: false`
  with `why` = "damaged: counting the tiles failed 5 times (<SQLite's
  message>)" (a collection: "damaged: removing a deleted area's tiles
  failed ..."), as a damaged file was before. It can be deleted from the
  page; the next start opens it and tries again. Measured with one random
  page written into a 90,000-tile set's index (the reviewer's case): set
  aside 4.5 s after the start, the healthy set beside it counted, the
  receiver at 1 % of a core during the waits and after (before: 76 % of a
  core for ever, the set behind it never counted).
- The open and the first look refuse a file whose tables are not what the
  receiver makes (every receiver since the first made them so): `tiles` and
  `kraken_none` need `zoom_level`, `tile_column`, `tile_row` declared with
  INTEGER affinity and a UNIQUE, not partial index on exactly those three
  in that order; `metadata` a unique index on `name`; `kraken_areas` an
  `id INTEGER PRIMARY KEY AUTOINCREMENT` (ids never re-used). Listed
  `usable: false`, `why` = "it is not a saved-areas file as this receiver
  makes them: <which table>"; an upload of such a file gets 415 with that
  text. (The look uses `pragma_index_list` / `_info` / `table_info`; a
  read-only connection's authorizer refuses those, so it is lifted for the
  look and put back.)
- While a set is counted the state says `"counting": true` on it (absent
  otherwise). `done` / `tiles` in the state, and `total` / `done` in the
  answers of `/maptiles_missing` (both forms), may be low meanwhile. The
  missing lists and the block bits stay exact: they read the file, and
  the `done >= total` shortcut is only taken once the count reaches the
  total.
- A deletion's collection (below) or the rule-11 pass after the start
  subtracts what it removes from these counts, so the row may be written
  while a deletion is still collecting. The open after it trusts the
  counts, and the pass removes the rest.
- While the receiver runs, another program's commit cannot raise the
  counter the row is checked against (the file is in WAL mode). So the
  clean stop writes the row only if the write connection's `PRAGMA
  data_version`, read after the checkpoint, still has the value read at
  the open, and again (from a new base: the switch to DELETE mode moves it)
  with the write lock of the row's own transaction held. Tested with
  SQLite 3.37: `data_version` moves when another connection commits or
  checkpoints (WAL and DELETE mode), not for the connection's own commits
  or checkpoints, nor another's reads or close. The receiver's own readers
  never write (read-only, no checkpoint on close), so only another program
  moves it. Another program only reading: the row is written and
  believed; deleting 5 tiles while the receiver runs: no row, the next
  start counts and lists the 5 missing (the reviewer's case: before, the
  area showed 64 of 64 for good); another program's checkpoint alone: no
  row either (one count too many).
- Known limits: not seen is an edit made without SQLite (a byte editor, or
  a program that writes the counter back), a file replaced by a rename while
  the receiver has it open, and a commit by another program that falls
  between the check after the checkpoint and the switch to DELETE mode and
  closes the file again in that moment. An edit with SQLite while the
  receiver is stopped raises the counter or leaves a journal beside the
  file; one while it runs moves `data_version`.
- A forged row is believed: whoever can write the receiver's folder can
  put a managed file there whose row matches its header, and the counts
  it claims are shown (an area complete that is not: `/maptiles_missing`
  then answers "nothing missing" from `done >= total`). The row's numbers
  are bounded, so no arithmetic can overflow: `tiles` at most the file's
  size in bytes, each `done` at most its area's `total`; a row outside
  them is refused like a malformed one (counted). A file that comes through
  the page's upload route never brings a row: one in its metadata is
  deleted before the file is put in place, whatever kind of set it becomes
  (a failure refuses the upload, 500). Before this, an uploaded managed
  file's row was believed when its counter matched.
- "Too low, never too high" (9.4) holds for a file whose keys are whole
  numbers and whose row is the receiver's own. A hand-made file with
  real-number keys is set aside when a walk reads one, but a count over a
  range (`tile_column BETWEEN ..`) can take such a key for a tile before
  that: there `done` may be high (at most `total`).
Measured here with 64 areas over the same 1,987,933 stored keys (each
area at the limit, 106 MB file), a small vector set and a raster set
beside it:
- A clean restart: the first state 0.2 - 0.3 s after the start, the counts
  exact, no counting. Before the fix: 11.6 s, every set waiting for the
  count.
- After a SIGKILL at full speed: the first state after 0.2 - 0.3 s, with
  `counting`. The count is done 9.2 - 16.9 s after the start (128 M keys
  counted), exact. Before the fix: 13.2 s until any state.
- After a SIGKILL with the reviewer's 5x slowdown (SIGSTOP / SIGCONT, 20 ms
  running of every 100): the first state after 0.7 s, all three sets
  usable. 37 - 62 GETs of the big set while it was counted answered 200 in
  0.02 s at most. The count was done 76 - 128 s after the start, exact.
  Before the fix: the first state after 30.6 s, the big set "not usable:
  can't open it for writing: interrupted" until the next restart at full
  speed.

**Missing by block.** A reader thread: the area's rectangles at level `L`
cut to the block give the bits; the held keys inside them (tiles and marks,
by the column / range rule above) clear theirs; `n` is the population count.
An area with `done >= total` answers at once without the file. 8192 bytes
-> 10,924 base64 characters a block; the list form (`max`) walks a cells
area by 256-row bands in (level, y, x) order and keeps its per-area cursor
as before. A rectangle area's list form goes in the same order by chunks of
rows: the held keys of the chunk's rows (by the column / range rule) set
bits in a bitmap of rows x the level's columns, then the rows are walked
until `max`. The first chunk is 65,536 tiles, each next one twice the last
up to 1,048,576 (128 kB of bits; a level wider than that: one row a chunk).
A request costs what its `max` needs, holds one chunk's bits, and gives them
back. One rectangle area of 1,960,000 tiles (1400 x 1400 at z 11), all
held but its first tile: `max=1` 0.04 s (before: 0.99 - 1.03 s); 8 at once
0.07 - 0.25 s (before: 1.07 - 4.34 s); the receiver's RSS 54 -> 59 MB
and 46 -> 51 MB in two runs (before: 54 -> 246 MB, and it stayed).
`max=2000` walks every row to the end: 0.78 - 0.88 s (before: 0.90 s).

**Batches.** The route needs `Content-Length` (411 without, 400 not a
number, 413 above 16 MiB before a byte of the body is read); the body is
collected on the loop thread into one string reserved to that length
(memory only: no SQLite, no file). At most 3 bodies at a time (48 MiB at
worst): a fourth request gets 503 + `Retry-After: 1` at once; a body that
never completes (client gone, wrong length) gives its slot back when uWS
aborts it, and a completed one when its answer is sent. The store's writer
thread first tests the `who` rule (409 while another page saves from the
set), then parses it, checks every record (in order; the first bad one answers
with its number: 400 / 409 / 413 / 415), checks the reserve (Fine rule 12:
the sum of `post_cost` of every record, like a queue of single posts, plus
the WAL debt and the uploads in flight; 507), then stores it in one
`BEGIN IMMEDIATE` transaction - each record as a single post would be, a
later copy of the same tile wins - and answers 204 only after `COMMIT`
(else `ROLLBACK`, 507 when the drive is full, 503 otherwise). The area is
taken (`who`, `active`) only once every record passed and there is room,
and given back as it was if the transaction fails: a refused batch changes
nothing. A single post never takes `who` and marks the area active only
when it is stored. `done` and the tile count change after the commit. A SIGTERM / SIGKILL while
batches arrive leaves each batch whole or absent (tested, section 10's
tests). A batch of 4096 small tiles takes 0.03 s here.

**Deleting an area among many.** Deleting an area that leaves others:
the ack waits only for one transaction that removes the area row, sets
`kraken_gc = 1` and the extent. The area's keys are then collected by the
writer in slices between other work, each slice one transaction. A slice
reads at most 2000 keys or for about 20 ms (but always one statement: a
slice that starts late still moves on), in key order from a cursor
(level, rectangle, column, row; tiles first, then the marks), with `LIMIT`.
It deletes the keys that none of the areas *that can overlap the deleted
one* covers. Which areas can overlap is tested once per area, before any
key, level by level on their rectangles (the boxes first, then the
rectangles sorted by `x0`). An area added meanwhile is tested when the
collection first sees it, so a re-added area keeps what is still there.
The answers are kept per area id and dropped when an area of that id is
added or deleted, so none outlives its area (ids are not re-used anyway:
`AUTOINCREMENT`, checked at open).
So no slice grows with the number of areas, and other sets' posts and
batches run between slices. The deleted area's tiles stay served until
their slice removes them. The rule-11 pass after an unclean stop is the
same, over every key of the file and against every area. The log says
when it ends: "the deleted area's tiles removed (<n> tiles, <k> other
areas overlap it)". Measured with one full area of 1,987,933 keys:
- Beside 63 disjoint empty areas at the limit (the reviewer's case): the
  ack after 0.002 - 0.007 s (before: 7.97 s). A one-tile batch into
  another set, every 0.05 s meanwhile, answered in 0.072 s at most (before:
  7.97 s). The tiles were gone 22.9 - 28.6 s after the ack.
- Beside 8 areas over the same keys and 55 disjoint ones: the ack after
  0.002 - 0.003 s (before: 7.18 s), the other set's batches 0.017 s at
  most (before: 7.15 s). The collection read the 1,987,933 keys and
  removed none, in 0.9 - 1.5 s.

**`/vendor/`** (`vendor_get`, read per request like the page; both go out
gzip'd once `gz_cache.hpp` has compressed that version of the file). The path is
checked as text before the disk: 1 - 4 segments of
`[A-Za-z0-9][A-Za-z0-9._@-]{0,63}`, none holding `..`, the last ending
`.js`, `.mjs`, `.css`, `.json`, `.png` or `.txt` (so `%`, `\`, NUL, an empty
segment, a leading `/` or `.` never reach the disk: 404). Then the disk:
`web_vendor` (cwd-relative) must be a directory - it may be a symbolic link
to one, which is how Docker's `link_files` puts it into `/data/kraken_doa`;
below it no component may be a symbolic link (checked one by one with
`symlink_status`, a link that stays inside included), the last must be a
regular file (not a FIFO, a directory or a device) of at most 8 MiB, and
its canonical path must lie inside the folder's canonical path. Every
failure is the same 404. Answers: `Content-Type` by extension,
`X-Content-Type-Options: nosniff`, `Cross-Origin-Resource-Policy:
same-origin`, `Cache-Control: no-cache`, `ETag` = `"<size hex>-<mtime
hex>"`; `If-None-Match` (the tag, a list holding it, its `W/` form, or `*`)
-> 304 without a body. No `Content-Security-Policy` here: a worker script
runs under its own response's CSP, and MapLibre's worker must fetch the
tiles. The Host / Origin check as on every route; no token, no
`X-Kraken-Offmap`. Packaged in the Dockerfile `COPY`, `link_files`,
`.dockerignore` and `windows/package.sh`.

**`OFFMAP_MAX_VECTOR_AREA_TILES` = 2,000,000**, measured on the dev machine
(x86-64, NVMe). With ONE cells area of 1,922,394 tiles (z 14, zmin 0, 7
cells) and the smallest gzip tiles (117 MB file), at 3c63306f:
`OFFMAP_ADD` 0.08 s; a full block scan (42 blocks) 0.12 s empty, 0.69 s
with all but 1370 held; the fill by 470 batches of 4096 14.6 s (132,000
tiles/s, the slowest batch 0.07 s); a restart with `done` counted 0.7 s; a
second area of 1.4 M tiles over it 0.14 s; receiver RSS 59 MB; the state
message 696 bytes. Deleting that one area took 0.68 s to the ack and 8.1 s
in all, with the keys read inside the ack's transaction; that is no longer
how it works. With MANY areas (64, each at the limit, after this fix
round): a restart counts nothing before the set is listed. A count after
an unclean stop takes 9 - 17 s for 64 x 1,987,933 keys, in slices, with
the set usable. The ack of a deletion takes 0.002 - 0.007 s whatever the
other areas, and the collection holds one slice (at most 2000 keys) in
memory. All of these are measured above.
On a Pi 4 with an SD card these are **estimates, not measured**: SQLite's
CPU work about 5x slower and random writes 10 - 20x slower, so roughly
0.5 s for the ADD, 3 - 5 s for a full block scan, the ack of a deletion
at once and 2 - 5 minutes for the rest of it, and 10,000 - 30,000 tiles/s
stored (far above what a download from the source delivers); a count of
64 areas at the limit after an unclean stop takes minutes there (the set is
usable meanwhile). Nothing of it runs on the loop thread. A larger limit
would make the counting and a deletion's collection longer, not the ack; 2,000,000 tiles hold z 14 for about
1,200 x 1,200 tiles at that level (some 2,000 km square at 45 degrees of
latitude), z 13 for four times the area.

**Tests** (scratch, not committed; the TEST receiver on its own ports,
tiles only from the local fixture): the contract clause by clause (97
checks); cells against `cells_vectors.json` (70 areas with their blocks and
probes, 22 invalid lists, 6 edge cases, 8 big ones) and against an
independent Python implementation on random lists, with the broken forms
refused; store invariants over random add (cells and rectangle) / post /
batch / mark / delete / rename / restart; batches all or nothing (a bad
record first, in the middle, last; cut short; a wrong length; 4096 / 4097
records; 16 MiB / + 1; 5 bodies at once; SIGTERM and SIGKILL while 3
clients stream batches); `/vendor/` traversal (`..`, `%2e`, `%2f`, `\`, NUL,
leading `/`, links in and out, a FIFO, over 8 MiB, Host / Origin, 304, the
token not needed); vector file sets (the Vaduz fixture, another schema,
non-gzip tiles, hostile json rows); the 1 Hz broadcast under batches and
block scans on a slow-store build; scale at the limit (above). Mutants
(cells: shift, `>=` for `>`, a rectangle end, the ancestors dropped, their
dedupe dropped, the sort / nesting checks; a batch in several
transactions; links followed; `..` allowed; block scans on the loop
thread) each fail their suite.
The fix round's stages, each failing on 395c184c and passing after:
- the slow restart above;
- the deletion among 63 / 8 + 55 areas;
- the rectangle list form with its RSS;
- refused batches (outside the area, 0xff bytes, a bad record after a
  good one, a PNG in a vector set, a single POST outside) leaving the area
  free;
- the direction controls.
Further cases:
- Changes while counting, on a test build whose count slices are slowed
  (30 ms a slice, one column / 20 keys a step). Three random runs of about
  270 single posts, marks over tiles, batches, an area deletion and a
  re-add, all while the state said `counting`, on overlapping rectangle and
  cells areas. Each run ends with every `done` and `tiles` equal to a
  fresh count over the file, the clean stop's row equal to it, and the
  start after it trusting the row.
- The counts row: after a clean stop it holds the fresh counts and is gone
  once started; a SIGKILL after changes leads to a count; a file edited
  with SQLite while stopped (10 tiles deleted) leads to a count; an older
  copy put back is trusted and exact; a stop during a deletion's
  collection, then the rule-11 pass, ends exact; an area deleted and added
  again during its collection keeps what is left, counted right; an area of
  tiles and marks deleted leaves none of either.
- The state's size at the caps.
Mutants, each caught:
- a post into a part not yet counted counted at once;
- the count cursor a chunk ahead;
- the row kept at open; the row's counter not checked; both together;
- the overlap pre-test inverted, or dropped (the log line; dropped, the
  collections took 39.8 s instead of 28.6 s and 14.8 s instead of 1.5 s);
- the marks' pass reading the tiles table;
- a slice that starts late reading nothing (the rule-11 suite on the
  slow-store build: the deletion never got on);
- the slice bound dropped (the other set's batches);
- the rectangle list unbounded;
- a batch taking the area before its checks.
The row kept at open alone is caught only by "gone once started", because
the counter check rejects the stale row after the WAL work raised the
counter; the row and the counter are each enough for the SIGKILL case.
Fix round 2's stages, each failing on e553b3a6 and passing after (hooks
for a test build, read from the environment: no count ever runs; the first
n count / collection slices fail):
- a damaged page in a set's index (above): set aside, the set behind it
  counted, the writer idle; deleting it from the page; set aside again
  after a restart;
- a `tiles` table without its unique index, one key 20,001 times (by
  hand and through the upload route), and one whose `tile_row` is declared
  TEXT: refused at the open / 415, the reason shown (before: 86 % of a core
  for ever, the upload taken);
- 25,000 keys with a text column, and 25,000 with a real-number column, in
  a file of the right shape: set aside (before: 88 % of a core for ever);
- a deletion meeting real-number keys in its range walk, its column walk
  and the whole-file pass after a crash: set aside with the reason;
- three failing count slices and three failing collection slices: done
  after waits of 0.5 s and 1 s; every collection slice failing: set aside
  after five, the writer idle meanwhile (before: retried at once, 650,000
  times in 11 s);
- a 2-tile set behind a 360,000-tile set (named to come first), the
  receiver slowed 4x: the small one counted first;
- 5 tiles deleted with SQLite while the receiver runs: no row, the next
  start counts and lists them; another program only reading: the row
  written and believed; another program's checkpoint: no row;
- a set just made: not `counting`; a JPEG as the first tile of a raster set
  not yet counted: `format` jpg in the state and the file;
- forged rows with `tiles` 2^63-1, 2^62 and the file's size + 1: refused
  and counted (before: believed, 2^63-1 + 1 wrapped to 0); an upload with a
  row claiming every area complete, and a plain file with a row: the row
  gone, the set counted (before: believed, nothing listed missing);
- an area given a deleted area's id (a test build without the
  `AUTOINCREMENT` check, the reviewer's file): its tiles kept.
Mutants, each caught by its stage: no back-off; no set aside; the cursor
check (by the text-key stage); each of the three collection walk checks;
first in the list for the smallest file; no `data_version` check; the
format's "first tile" from the old guess; a new set born `counting`; no
bound on the row's `tiles`; no strip at upload; the overlap answers kept;
no structure check. The size bound is caught only with the structure
check and the cursor check both dropped: with a unique whole-number key
it cannot be reached; with the structure check alone dropped, the cursor
check sets the file aside, and with both dropped the size bound does.
Not run: MinGW, zig (Linux glibc), Docker, a Pi, TSan.

## 11. Vector maps: page notes - drawing

Written 2026-12-16 by the vector renderer's author (`kraken_doa.html`,
section "🗺 VECTOR BASE MAP (MapLibre GL)", right before "🗺 OFFLINE MAPS";
the hooks in the map's code are marked 🗺 and name the section). Section 9.7
is the contract; this is how it is met and what was decided. Fix round 1
(the same day, after an independent review): right-to-left labels, the
tile size limit and the crash guard, retries while hidden, the missing
tiles of the view, a library load tried again, the keyboard focus, the
credit's length, the 401 notice, the inner-code notices (texts S, T) and
the vendored files cut to what the page loads. Fix round 2 (2026-12-17,
the review's second pass): the crash guard rebuilt (a mark per page, a
heartbeat, cleared by state), the right-to-left plugin given as checked
bytes, a tile body that breaks off asked again, a failed start 'err', the
rows' tip through `tipText`, "loading…" on the row picked only. Fix round
3 (the review's third pass): the crash guard counts starts that did not
survive instead of marking busy pages (Chromium writes localStorage to disk
up to a minute late, so after an unclean end of the whole browser a mark is
the state of up to a minute before: a false alarm); the plugin given also
in MapLibre's 'requested' state; the map no longer waits for the plugin.

**Code map.**
- Globals block: `vec` (the library's state `lib` '' / 'load' / 'ok' /
  'err' (picked again, it tries again) / 'fail' (no WebGL: not in this page)
  and `why`; `map` / `el` the MapLibre map and `#map-vec`; what was last
  applied to it: `sid`, `gen`, `theme`, `w`, `h`, `dpr`, `max`, `cam`; the
  tiles' bookkeeping `missing`, `retry`, `cells`, `done`; `lostAt` (the
  losses of the graphics context); the crash guard's `strike` (this page
  holds one), `okT`, `pollT`, `rend` (MapLibre's renders since the strike),
  `chk` (judged at load, or a layer picked), `guardOn`, `swept`, `crash`
  (the notice); `inflight` (tiles being fetched); `rtl` (the plugin: '' /
  'busy' / 'just' / 'have' / 'set') and `rtlB` (checked bytes not given
  yet); counters for
  the tests, `big` among them), `VEC_NONE`.
  `mapState.vecTheme` ('auto' / 'light' / 'dark').
- Hooks outside the section (one line each): `offOnState` makes a `pbf`
  set's layer with `vecLayerOf` (null for a schema other than `shortbread`:
  no row) and calls `vecOnState`; `mapDrawNow` asks `vecFrame(L)` first -
  true: `vecClear` instead of the background and the graticule, and no
  tiles (`offSetShown` is not asked for a vector layer); `mapRenderStatus`
  takes the notice from `vecNotice` for a vector layer and from
  `vecCrashNotice` for any other; `mapLayerKey` passes over a vector set
  this browser can't draw now ('err' / 'fail'); `mapLayHtml` / `mapLaySet` /
  `mapLaySync` - the row (`vecRowHtml`), the Vector Style row (`vecThemeRowHtml`, always shown; Order 14),
  `vecPicked`, `vecLaySync`; `mapLaySet` compares with the layer SHOWN
  (`mapLayerKey`), so a vector set stored but passed over can be picked
  again; `driveDaySet` redraws (Auto follows Day / Night); CSS `#map-vec`,
  `.ml-why`, `.ml-row.dis`, `.ml-vt`, `.map-attr .vec-own`, and
  `:not(#map-vec)` in drive mode's rule that hides the pane's other
  children.
- The Layers rows' HTML does not depend on the library's state (a menu
  rebuilt under the keyboard's focus drops it to `<body>`): `vecLaySync`
  (every `mapLaySync`) sets the row's class, tip, "not loaded" / "needs
  WebGL" (every vector row: the library's state) or "loading…" (the
  row picked only) and `disabled` in place (the Vector Style row stays
  shown also for 'fail' since Order 14 - the choice is still stored). The tip is compared through `tipText` (the page's tips move a
  `title` to `data-tip` at the first hover): until fix round 2 it was
  written back at every sync, against the page rule (`t10_misc rows`).
- The layer object: `{name, max, saved, vec: true, osm: true, areas, attr,
  light}` (`light` a getter: the theme), so every reader of `mapLayer()`
  (the rings' colour, the credit, the zoom limit) works unchanged.

**Staying in step.** At every frame the page draws whose view or size
changed, `vecFrame` sets MapLibre's camera from the page's view - centre
`mapUnproj(mx, my)`, zoom `mapState.z - 1` (MapLibre's world is 512 px at
zoom 0) - with `jumpTo`, then `redraw()`: MapLibre renders synchronously in
the same task, so the two canvases always show the same view (MapLibre's
own pending frame is cancelled). A frame for the overlays alone (the DoA
data redraws the map about twice a second) leaves MapLibre's picture as it
is: it is already that view (`vec.cam`, a key of zoom, centre, size and
pixel ratio). MapLibre draws by itself only when a tile arrives or the
style changes, never in a loop. No animation of MapLibre's: `fadeDuration` 0, the style's
`transition` 0, no `easeTo`/`flyTo`. Not interactive (`interactive: false`,
no controls, `pointer-events: none` on the container, its canvas out of the
tab order and `aria-hidden`), so every gesture is the page's.
- The box: `#map-vec` is the pane's box (CSS 100%, like `#map-canvas`), its
  canvas 100% of it. Both apps draw at the rounded size (`mapW` x `mapH`,
  MapLibre's `clientWidth` - equal, measured) and both canvases are
  stretched by the browser to the same, possibly fractional, box. A frame
  between a layout change and the page's `mapResize` is therefore stretched
  alike in both.
- Size and pixel ratio: when `mapW`, `mapH` or `mapDpr` change, MapLibre's
  `setPixelRatio(mapDpr)` and `resize()` run BEFORE the camera is set (a
  camera set before the resize would draw that frame with the old size).
- `maxCanvasSize` stays MapLibre's default 4096 x 4096: a larger map (a 4K
  drive screen at 3 device pixels per CSS pixel) is drawn with fewer device
  pixels, still in step (MapLibre lowers its own pixel ratio; tested). It
  keeps the canvas within what phone GPUs allow.
- View limits: the page's own (zoom 2 - 22, no rotation, no pitch:
  `maxPitch: 0`) - except in drive mode's Heading up and Tilted views
  (*nav-view.md*, 2026-12-20): there the camera gets the vehicle's bearing
  and a pitch of 50 degrees (`jumpTo` with `bearing` / `pitch`, the limit
  raised to 60 with `setMaxPitch` and set back to 0 on leaving, the map at
  the pane's size and the device's pixel ratio - `dvMl`), and the page's
  canvas is put on the same perspective with a CSS `matrix3d` fitted to
  `project()`. The map stays non-interactive. MapLibre's own constraint would zoom in where a tall map is
  higher than the world (page zoom 2): `transformConstrain` is the identity,
  and `vecClear` paints the page's background above and below the world's
  rows. `renderWorldCopies` on (the page wraps horizontally the same way).

**Tiles.** A protocol `kmapv://<set>/{z}/{x}/{y}?v=<gen>` (`addProtocol`,
`vecTileLoad`), not a plain URL, because MapLibre can't send the header and
the token itself and because a tile none of the set's areas holds must not
be asked at all:
- Coverage (`vecCovers`): a rectangle area by `offIn`; a cells area by its
  cells (`GET maptiles_area`, once per area version, `vecCellsOf`; until
  they are known its rectangle - a superset). Not covered: refused at once
  with `VEC_NONE`, no request.
- A refusal or any error makes MapLibre keep the nearest ancestor it has
  LOADED (an `errored` tile); a 404 handed to MapLibre as such would be an
  EMPTY tile that hides the ancestor - so a 404 is refused the same way and
  remembered (`vec.missing`, at most `VEC_MISS_MAX` = 4096 keys, the oldest
  dropped). Limit (kept, no workaround: the open question of the review): MapLibre asks only the tiles of the
  zoom it shows, so an ancestor it never loaded (the map opened, or jumped,
  straight to a zoom the set lacks there) is not fetched: that spot shows
  the background until zoomed out. A set's areas are saved with every zoom
  from `zmin` to `z`, so this is a tile missing inside an area (still
  downloading, or a failed one), not a normal view.
- Tiles saved while shown: `vecOnState` (each state) sees the set's done
  count grow and, at most every 2 s, `refreshTiles` for the remembered
  missing ones that are IN VIEW (`vecInView`: the tile's square against the
  page's view, a tile's margin, the world's copies side by side); the rest
  stay remembered. One out of view needs no refresh: MapLibre keeps no
  errored tile, so it asks again when the tile comes into view. (Until fix
  round 1 the first 512 remembered were refreshed and the rest forgotten:
  after a long look around a large area the tiles of the view never came;
  `t9_retry miss`.) The count to compare with is taken when the set is shown
  (`vecDoneOf`), not at the next state: tiles saved at once may come in one
  state (a race `t3_tiles` once caught).
- 5xx / no connection - and a body that breaks off while it is read (a
  stream error: until fix round 2 only a rejected `fetch()` counted, and a
  tile cut half-way was never asked again while the view stayed;
  `t10_misc cut`) - asked again after 2 s, doubling to 60 s while in
  view (`vecRetryLater`, one timer). A body over the size limit or one that
  is not a tile (broken gzip inflated by the page, a protobuf MapLibre can't
  parse) is "broken": refused, not asked again (`t10_misc quiet`). A retry that falls due while another
  base map is shown stays due and is asked when the vector map is shown
  again (`vecFrame` re-arms the timer on the change to shown); before, it
  was dropped and the tiles stayed blank until a pan (`t9_retry hidden`).
- The HTTP cache: the receiver sends a tile `private, max-age=300`, a 404
  `no-store`. `?v=` is a hash of the set's areas (id, `created_ms`, zooms,
  rectangle, cell count); the receiver ignores the query string. An area
  deleted and saved again is a new address (`setTiles`), so the browser's
  cache can't show the old tile.
- The receiver sends gzip with `Content-Encoding` (the browser inflates); a
  body that still starts `1f 8b` is inflated by the page
  (`DecompressionStream`). MapLibre's errors go to its `error` event (a
  listener keeps them out of the console; counted in `vec.errs`).
- Size limit: a body is read as a stream (`vecTake`) and dropped past
  `VEC_TILE_MAX` = 8 MiB inflated - the reading stops, so the browser
  inflates no more; the tile is refused like a missing one (quiet, the
  ancestor stays; counted in `vec.big`). The same limit on the page's own
  inflating. Measured (inflated): the largest tile of the real fixture
  (Vaduz, zooms 0 - 14) is 199,765 B (zoom 7); a 45 MB `.versatiles` set of
  8,591 tiles has none above 23,205 B - 8 MiB is 40 times the largest real
  one. The receiver stores a tile of at most 2 MiB (compressed).
- Zoomed in past the set's deepest zoom: the source's `maxzoom` is the
  set's, MapLibre draws those tiles enlarged, still sharp.

**Styles.** `VersaTilesStyle.osm({theme: 'colorful' | 'colorful-dark',
projection: 'mercator', sky: false})` with the tiles above and the sprite
`base` at `<page>/vendor/versatiles-style/sprites/base`; `glyphs` deleted
(labels in the device's own sans-serif), the source's attribution deleted
(the credit is the page's). `vecStyleFor` builds it; the style names no
other host (tested: no request leaves the receiver). Right-to-left labels
(Hebrew, Arabic): MapLibre's plugin (`web_vendor/rtl-text`, about 148 kB,
WebAssembly inside). A plugin that FAILS to load ('error') makes MapLibre
leave out every label after the first right-to-left one in a tile's label
layer - Latin ones too, for the page's life (`symbol_bucket.ts`: text is
shaped only when the plugin is 'unavailable' or parsed) - while without a
plugin ('unavailable') it draws them unshaped. So the worker's load must
not be able to fail: the page fetches the file itself with the library's
files (`vecRtlFetch`), checks its length and SHA-256 against
`VEC_RTL_LEN` / `VEC_RTL_SHA` (`crypto.subtle`: the page is HTTPS or
localhost; where it is missing - plain HTTP to another host - no plugin is
set, labels unshaped) and gives MapLibre a `blob:` address of those bytes
(`vecRtlGive`: `setRTLTextPlugin(blob, true)`, kept for the page's life,
once MapLibre runs - after `setWorkerUrl`). Lazy: the worker reads the blob
when it first meets such a label. It is given while MapLibre's state is
'unavailable' or 'requested' - 'requested' is where a tile met such a
label and found no address; MapLibre then loads the plugin at once and
reloads its vector tiles, so the labels already drawn are shaped (round 2
gave it only in 'unavailable': after a failed fetch and a right-to-left
label met, the retry fetched the file and set nothing - the labels stayed
unshaped for the page's life; `t10_rtl again`, mutant `rtlreq`). The map
does not wait for the plugin: the library's start waits for its fetch at
most `VEC_RTL_WAIT` = 2 s (in time, the plugin is set before the first
tile); later bytes are given when they come (`t10_rtl slow`: the file held
8 s, load 20: the map drawn 3.5 s after the pick (5.6 s at load 29 in
the final run - the library's own start) with the labels
unshaped, the plugin loaded at 8.7 s and the labels already drawn shaped in
place - Hebrew's lamed moved to the right end, Arabic joined into one run
of ink - with no reload by the page; mutant `rtlwait`, round 2's: the first draw
after 9.5 s). A fetch that has not ended after `VEC_RTL_GIVEUP` = 60 s is
aborted and tried again at the next map made (`t10_rtl never`). The page and
`/vendor/` are served without a Content-Security-Policy, so the CSP worker's
`importScripts` of a same-origin `blob:` address is allowed (tested: the
plugin loads, the file asked once). The worker's own rules come from the
headers of its script (`/vendor/maplibre/maplibre-gl-csp-worker.js`): a
Content-Security-Policy added there one day must allow `blob:` in
`script-src`, else the plugin goes to 'error' and the labels are left out
again (`t10_rtl blob` would then fail). A fetch or check that fails sets
nothing (MapLibre allows one call per page) and is tried again when the
vector map is next made (`vecRtl` in `vecMake`; not for the map made right
after a try that failed during the library's load). Checked bytes that
came while the library failed are kept (`rtlB`) and given when it runs. Before fix round 2 the page gave MapLibre the
file's address after a GET that only checked HTTP 200: the file removed,
cut to 60 % or replaced by an HTML page between that check and the first
right-to-left label left every label after it out - Latin too - for the
page's life (`t10_rtl late`, `bad`). The README's "to update" note names
the two constants (`t7_paperwork` checks them against the file). Light /
Dark / Auto: the
Vector Style row in Layers -> Base map (three buttons, the choice per
browser in `mapState.vecTheme`; "Style", shown only with a saved vector
map, until Order 14), the same choice as the online Vector layer's; Auto is
light, and in drive mode follows its Day / Night. A theme change is
`setStyle(..., {diff: true})`. Labels:
VersaTiles' default, the local name.

**Lifecycle.** The library (`/vendor/maplibre/maplibre-gl-csp.js`, the
style generator; the worker by `setWorkerUrl` with an absolute address) is
loaded when a vector set is first shown, never with the page. Picking a
vector set first checks WebGL (a test context, let go at once). No WebGL:
`vecFail` with 'fail' - the row says "needs WebGL" (why in its tip), is
disabled for this page. A vendored file that does not come (the worker is
fetched once to know it is there) or the map failing to start: 'err' - the
row says "not loaded", why in its tip, and stays pickable: picked again, it
tries again (a script that failed is removed from the page, one that ran is
not loaded twice). The same for a map that does not start (`new Map()`
throws - a WebGL context refused once): 'err', not 'fail' (until fix round
2 it was 'fail' until a reload; `t10_misc mapthrow`). Which file and why:
the file is asked once more - a 404 says "an older or damaged installation:
install it again - pick another base map, or this row again once it is
repaired", anything else names the status or "no connection". Either way the map goes back to the layer shown before it
was picked in this page; a stored choice made elsewhere stays stored and
the provider's first layer is shown (picking the row then tries again:
`mapLaySet` compares with the layer shown). Hidden (another base map, the
map pane closed): kept for 60 s (picking it again is instant), then removed
(`map.remove()`: its GPU memory, tiles and worker go). A lost graphics
context: the page draws its own grid with the notice until MapLibre
restores it; not restored within 5 s: the map is made again; the third loss
within 10 minutes (`VEC_LOST_N` 3, `VEC_LOST_MS`; older ones do not count)
turns it to 'err' (the row says so; picked again, it tries again).

**The crash guard** (by strikes since fix round 3). One stored tile can
still take the tab's memory, or its thread for minutes (below), and a
reload would draw the same view again. Round 2's guard - a mark per page
while it loads or draws, kept alive by a heartbeat, judged dead after 30 s
- could not be made right: Chromium writes localStorage to disk in batches
(the review measured 5 - 57 s late), so after an unclean end of the WHOLE
browser (power cut, kill, OS crash) the mark on disk is the state of up to
a minute before - the review's G1: the map dragged, idle 40 s with no mark,
the browser killed, started again: "did not finish drawing", the raster
layer shown and stored, a false alarm in the field case this is for (a
kiosk or tablet that loses power). It also held only 30 s after a crash
(G2: four crashes in a row before it tripped), refused a pick (G4), guarded
one of two pages loading at once (G5) and only postponed the review's case
(d). Now the guard counts starts of the map that did not survive:
- One key per strike (fix round 10): `kraken_vec_strikes.<page id>` =
  `{sid, t, prev, b}` - the page's id `GUARD_DOC` (one per page load), `b`
  its heartbeat - written and removed only by that page. Round 9's single
  shared record lost strikes' removals when several tabs ended in the same
  instant (a window closed, the browser quit): each page read the record,
  took its own strike out and wrote it back, and the writes overwrote each
  other - the next tab found 2 - 3 strikes of pages that had ended in
  order and tripped (the coordinator's `k_v9tabs4.py atonce`, 3 of 3). With
  a key per page there is nothing to merge. The trip lists the keys
  (`guardList`); a key unreadable or older than `VEC_GUARD_KEEP` is removed
  there. The old shared record `kraken_vec_strikes` = `{sid, n, t, prev,
  s}` (pages of fix round 9, `s`: `{k: page id, b}`; pages before it, `n`
  only) is still read - its strikes count as before (`n - s.length` as
  strikes of pages that ended) - and never written; a page before round 10
  in another tab ignores the per-page keys (it misses the new pages'
  strikes - it trips less, never falsely). The old `kraken_vec_guard*`
  keys are removed at the page's first map frame (`vecGuardSweep`).
- Whose strike counts (R9-14): a strike held by a page that is still
  alive is no crashed load - another tab waiting for its tiles (a slow
  receiver, a server that does not answer) must never trip. Each page
  holds a Web Lock named `kraken_guard_<its id>` from its first guard use
  (`guardInit`; the browser lets it go when the page ends, is reloaded or
  crashes); the trip counts only strikes whose page's lock is not held
  (`guardDead`, `navigator.locks.query`, asked when needed - a frame
  without the map until it answers, a few ms). Without Web Locks (a page
  not on https): the page's heartbeat in its strike, written every second
  while it holds the strike (`guardBeat`, from the guard's poll); a
  heartbeat that moved since the last look = alive, one `GUARD_DEAD` = 3 s
  old = ended (a recent one: decided when it is 3 s old). There, a hidden
  tab's timers may be slowed to one a minute, so its strike can count as
  ended. A page's own end (pagehide, the map removed in order, a new
  start) removes its own key; survival removes every strike of its set
  (the other pages' keys and the shared record too - the set drew here).
- A strike (`vecStrike`): when the page makes the MapLibre map for a set -
  at load for the stored layer, after a pick, or another vector set in the
  same map - it writes its key: the set, `t` now, and `prev` = the layer
  shown before. A `t` in the future (a clock set back) is taken as now.
- Survived (`vecGuardPoll`, every `VEC_GUARD_POLL` = 0.5 s while the page
  holds a strike): once the map has drawn its view - MapLibre has rendered
  since the strike, the style is loaded, the map is shown, the page is
  visible and nothing is loading (`vecLoading`: a tile of `vecTileLoad` in
  flight, or MapLibre's `loaded()` / `areTilesLoaded()` false; a refused,
  missing or errored tile is not loading) - `VEC_GUARD_OK` = 10 s later
  the set's strikes are removed (`vecRelease`). At once when the map is removed in
  order (`vecDestroy`: another layer picked and the map parked, a lost
  context, a failure), on `pagehide`, and when the page is hidden (or
  frozen) with its view drawn (`vecHiddenDrawn` on `visibilitychange` to
  hidden and on `freeze`: the same test without "visible" and without the
  10 s - `vecDrawn`). That is the phone glance: the page opened, the map
  looked at for a few seconds, the screen locked or another app opened -
  the OS may stop the page's timers within seconds and later discard the
  tab without `pagehide`, and until fix H1 that start stayed a strike
  (twice = a false trip on the third open, offline, in the field). Hidden
  while the view is still loading: the strike stays (the case the guard
  is for); visible again: as before. A page whose thread is frozen never
  gets there. (`freeze` in headless Chromium: `Page.setWebLifecycleState`
  frozen fires `visibilitychange` to hidden, then `freeze`; another tab
  brought to the front fires neither - headless pages stay visible
  (`PV/out/p_hide.txt`). No case was found where `freeze` comes without
  `visibilitychange`; it is listened to as well because the Page
  Lifecycle spec lets a browser freeze a page it has not hidden.)
- The trip (`vecTrip`): ONLY at page load, before the map for the STORED
  vector layer is made (`vec.chk`; a layer picked first sets it, so a pick
  is never judged; `guardTrip`): `VEC_GUARD_STRIKES` = 2 strikes of that
  set by pages that have ended, within 7 days -> the page shows and stores
  `prev` (the earliest of those strikes'; the provider's first layer if
  it is missing, gone or a vector set), removes the strikes counted and
  shows the notice "The saved map failed to draw <n> times -
  pick it again in Layers to retry." for a minute or until a layer is
  picked. A pick counts a strike
  like any start and is never refused.
- A set the page draws BY ITSELF in place of the chosen online layer
  (section 6, *Saved maps used by themselves*): strikes the same; the trip
  at load does not change the stored layer - the set is taken out of
  automatic use in this browser (`kraken_vec_noauto`, `{sid: gen}`), the
  notice names it, the chosen layer is drawn; picked in Layers and
  survived (`vecSurvived`), or its content changed (gen), it is used by
  itself again. Stage `t13_auto crash`.
- localStorage missing, throwing or full: every access is caught - no
  guard, the map works, no errors.

What follows, each with its stage in `t10_guard` (the commit is in each
output's first line):
- A crash at load on a remembered view: load 1 strike 1, load 2 strike 2,
  load 3 trips - at once, no waiting (`loop`: `Page.crash` and the tab
  reloaded at once, three times; then the row picked draws, counts a
  strike and survives; a reload draws). The page as merged in round 2
  tripped only a page opened 30 s after a crash.
- One crash, then a healthy start: never trips; that start's survival
  clears the strike the crash left (`healthy`).
- Several tabs (R9-14, scratch `PV/r9v/t/r9.py tabs`): four tabs opened
  5 s apart while their starts wait (the online layer's tiles never
  answered, cut, redirected; the saved map's tiles held 25 s by the
  receiver - picked, and drawn by rule (b)), then one reloaded: none
  trips; five reloads 1 s apart, then one more: none trips. A healthy tab
  open while another tab crashes twice: the third load trips; crash, the
  tab closed, a new tab crashes and is closed: the next tab trips.
- A freeze the same: frozen, the tab closed (or the browser ended), opened
  again: the second freeze, then the third start is guarded (`freeze`,
  poly370k in a browser held to 4 GiB, the stored layer and view on its
  tile, load 13 - 39: load 1 froze 5.2 s after its start (strike 1), the
  tab closed; a page opened again in the same browser did not answer
  (software WebGL: the browser's GPU process still busy with the frozen
  tab, as in round 2), so the close-and-reopen pattern could not be shown
  here and the browser was ended in order (SIGTERM) and started again on
  the same profile; load 2 froze 5.1 s after its start (strike 2), the
  same; load 3 came up on the raster layer with the notice, stored).
- ONE unclean end of the browser never trips, whatever the view was doing:
  the review's G1 - the map picked, dragged, idle 40 s, the browser
  SIGKILLed and started again on the same profile: the vector map, no
  notice, and the strike that start left goes when it survives; SIGTERM
  while dragging: the same (`kill`). (At most one strike can be on disk:
  the one of a start that had not survived yet.)
- A pick with a record n = 5 of that set (and round 2's dead mark of it):
  drawn, shown and stored, no jump to the record's layer, the strike
  counted (`pick`, the review's G4).
- A tab closed while loading leaves nothing (`pagehide`) - when the
  browser lets the page run `pagehide`: it ends a tab whose thread does
  not answer in time without it, and the strike stays. Seen in the final
  run at load 34 (the first close of a loading tab left its strike, the
  (d) tab added the second, and the page opened next tripped - a false
  trip); at load 20 - 23 every such close released. So two tabs closed
  in a row while starting the map on a heavily loaded machine count like
  two crashes. A tab closed
  while loading with its thread stalled leaves one strike, which the next
  page's survival clears: the review's (d) - the page opened at once draws,
  survives, and its reload 43 s after the close draws too (`stall`; as
  merged in round 2 that reload tripped).
- The view at the edge of the saved area, dragged off it while loading
  (tiles refused): the start survives (`edge`).
- Records: another set with n = 99, 8 days old, unreadable, n = -3: no
  trip, counted from 0; n = 99 of the set: trips; `t` a day in the future
  with n = 2: taken as now, trips; the old keys removed (`records`).
  localStorage full: drawn, no errors; refused: the guard's functions
  throw nothing (`storage`).
- The phone glance (`phone`): the view drawn, hidden 2 s later: the record
  gone at once (0.00 - 0.02 s); the tab then ended without `pagehide`
  (`Page.crash` while hidden) - the next two loads draw (n = 1 each: no
  leftover), no trip. Hidden while a tile is held back: the strike stays;
  ended so (`Page.crash`), it counts - the third such load trips; hidden
  while loading and visible again: survives as before (14 - 15 s). Not
  covered: hidden while still loading and then discarded, twice in a row
  (a phone locked during a slow first draw) - that is the crash case to
  the guard, and the third open trips.
- Stated costs: a crash more than 10 s after a start counts nothing by
  itself - the reloads do, so three crashes happen before the guard holds
  (the first crash, then load 2's and load 3's); two unclean ends of the
  browser in a row, each within about a minute of a page start (the disk
  lag keeps that start's strike), give one false trip; three pages made
  at the same moment (none survived yet): the third trips (`two`; two
  pages at once: neither trips). With two pages, the first to survive
  removes the record, the other's strike with it.
- Mutants: `strike1` (one strike trips), `nosurvive` (a start that
  survived is not cleared), `trippick` (judged at a pick too),
  `nopagehide` (no release when the page is left), `noguard`,
  `nohidden` (no release at hidden: `phone`'s first stages fail - the
  record stays 1 s, the next loads count n = 2 and the second trips) and
  `hiddenall` (released at hidden whatever the state: `phone`'s held-tile
  stages fail - the strike gone, no trip, and the hidden-then-visible
  stage loses its strike). Not
  caught: `idleonly` (survived by MapLibre's `idle` event alone) - in
  every view tried (the edge of the saved area, round 2's drags off it, a
  load there) MapLibre fired `idle` whenever nothing was loading
  (`PV/out/p_edge3.txt`: 56 `idle` to 16 `dataloading` over the drags),
  so with this build the event and the polled state agree; the state is
  kept because it does not depend on an event coming.

**What a hostile file can still do** (an MBTiles file put into
`offline_maps` by someone; measured with the review's sets, one zoom-14
tile 14/8624/5752 each, the view moved onto it at zoom 15.2; headless
Chromium, software WebGL, a 16-core x86 desktop at load about 16 - 38):
- Stopped by the size limit (the page answered within 0.2 s, MapLibre idle
  in 3 s, the ancestor kept; `t9_heavy`, `t9_crash`): `bomb2g` (2,079,126 B
  stored, 2,139,095,040 inflated - as merged it crashed the tab within 22 s
  in a browser held to 4 GiB, and the reload crashed again), `bomb256`
  (268 MB),
  `poly1m` (53 kB stored, 22,000,021 B inflated, 1,000,000 polygons - as
  merged the page did not answer for over 400 s; `t9_heavy_poly1m_base`:
  no answer within 60 s), a 64 MiB gzip body with and without
  `Content-Encoding`.
- NOT stopped (under 8 MiB, but costly to lay out): `flood300k` (6,079,364 B
  inflated, 300,000 features) - the page's main thread stalled up to 7.3 s
  while it loaded (idle after 13 s), a 20-step drag over it took 30 s (one
  stall 15.8 s), the browser's memory grew by about 860 MB; `cjk12k`
  (12,000 CJK labels): stalls up to 7.6 s, idle after 8.7 s, a drag after
  that is normal; `cjk3000`: 2.0 s; `flood20k` (410 kB): 0.2 s
  (`PV/out/h3_floods_r1.txt`, the review's `h3_heavy.py`); measured again
  in fix round 2 (`PV/out/m10_stall.txt`, load 50 - 62, wheel zooms
  included): `flood300k` stalled the thread up to 58 s.
- NOT stopped, and the page freezes: `poly370k` (the review's
  `h7_mksets2.py`: one tile of 19,821 B stored, 8,140,021 B inflated -
  under the limit - with 370,000 polygons) - the page stopped answering
  for more than 240 s (the review's `h5_poly370k`); in fix round 2's
  `t10_guard freeze` the page stopped answering 7.6 s after the view moved onto the tile (load
  36, a browser held to 4 GiB) and was closed 10 s later. No size limit can stop that: a real
  tile is at most 2 MiB as the receiver stores it, so 8 MiB inflated
  already needs a ratio above 4, and a tile far under 8 MiB can hold
  enough polygons. `VEC_TILE_MAX` stays 8 MiB; a limit on features or
  labels would need MapLibre's worker (no hook for it in 5.24.2) - not
  done. What brings the page back is the crash guard: the frozen start
  never survives, so after two of them the next load starts on the layer
  of before and says so.

**Other readers of the base map.** Which code reads the map DRAWN and which
the layer CHOSEN (they differ when a saved map is drawn by itself): section
6, *Saved maps used by themselves*. Nothing in the page reads the map
canvas' pixels or tiles (the `toDataURL` / `toBlob` / `getImageData` uses are
the station favicon, the spectrum picture and the path-loss work canvas;
`array_calculator.html` has no map). The map's own canvas holds only the
overlays over a vector map, so a future snapshot must draw both canvases.

**Credit and notice.** `© OpenStreetMap contributors` linking to
`https://www.openstreetmap.org/copyright`, `· data <date>` (the areas' own
`date`, a range when they differ), and a file set's own credit when it is
not OpenStreetMap's - cut to one line of at most 12em (`.vec-own`, an
ellipsis), whole in its tip: a long one (up to 200 characters) made the
credit box four lines tall and pushed OpenStreetMap's link under the DF
panel in the narrowest pane and on phones (`t9_ui credit`). The link's tip
names the ODbL and the address (offline it can't open). The offline notice
of the raster maps ("can't be loaded (no internet?)") never shows for a
vector set; its own notices: a lost graphics context; "the receiver does
not send the saved map's tiles ... asked again by itself" while tile
requests fail and none has come for 30 s; for 401 / 403 instead: "the
receiver refuses the saved map's tiles (this browser's API token is missing
or wrong) - reload the page and enter the receiver's API token when asked"
(a reload's connection asks for the token; the tiles keep being asked with
the back-off, so they come once it is right); and, over any layer, the
crash guard's.

**Cost** (`t8_cost`: headless Chromium, SOFTWARE WebGL - SwiftShader -, a
16-core x86 desktop shared with other work; the receiver's data stream
running; a 1500 x 950 window, page zoom 15.4 over the test town; CPU of the
browser's whole process tree; 10 s idle, then 10 s of a drag sent at 60
events a second; two runs, at load averages about 45 and about 18):
- Idle: the vector map costs what a raster one does - 0.35 / 0.34 of a core
  against 0.37 / 0.34 (most of it the page's spectrum and DoA work); the page
  drew about 20 frames for its overlays, MapLibre drew none. Before
  `vec.cam` MapLibre drew every one of them: 0.95 of a core (the suite's
  mutant `always` keeps that, and fails).
- Panning: software GL rasterises on the CPU, so a moving vector map is
  expensive here and depends on the machine's load: 1.4 cores (load 45) or
  3.8 cores (load 18) against 0.6 for a raster map; a page frame 25 ms or
  9.7 ms on average (95th percentile 63 / 20 ms) against 0.8 - 0.9 ms; the
  browser took 41 or 112 drag events in 10 s (each is sent when the last
  was handled, at most 60 a second; a raster map: 311 - 337), so the map
  moved in 4 - 11 steps a second. A real GPU does
  the rasterising in hardware; the cost on a Pi 4 / Pi 5 or a phone with
  its GPU was NOT measured here.
- Not an animation loop: MapLibre draws on a view change, a tile's arrival,
  a style change - nothing else (`idle_maplibre_renders` 0).

**Tests** (job scratch `PV/`, `run_all.sh` + `suites.list`; headless
Chromium over the DevTools protocol, real mouse / key input, software WebGL;
the TEST receiver on its own ports with a fake heimdall; the fixture's
MBTiles as a file set and a managed set made through the page's own
connection and filled by POSTs; a suite counts only after it was seen
failing on a mutant):
- `t1_step` - in step, exact: random window sizes, pixel ratios 1 - 3, zooms
  2 - 22, the desktop / phone / drive layouts, a window resize each (every
  MapLibre frame through it checked); 40 random points per view, MapLibre's
  `project()` against the page's `mapLatLonToScreen`, both in CSS pixels of
  the screen: within 0.5 px (measured: 0.000 px); the canvas' device size
  and box; the 4096 px clamp. Mutants caught: the zoom offset dropped, the
  pixel ratio ignored, the box shifted by 1 px, the camera set before a
  resize.
- `t1b_pixels` - real pixels: the buildings of the fixture's zoom-14 tiles
  (decoded from the MVT in Python, drawn as a mask) found in screenshots
  at pixel ratio 1 and 2, three views each: best offset (0, -0.25) CSS px,
  overlap 0.82 - 0.96 (the style draws buildings with a 2 px shadow and
  rounds corners). Mutants: shift, zoom.
- `t2_moving` - a recorded drag and wheel sequence (real input events):
  per page frame, the drawn position of 40 points against the page's own
  at that frame: 0.000 px over about 200 frames, at pixel ratio 1 and 2.
  Mutant: MapLibre left to draw on its own frame (a frame behind).
- `t3_tiles` - only this receiver is asked (every request logged; none to
  another host), the token and `X-Kraken-Offmap` on every tile, zoom past 14
  asks zoom 14, a cells area asks only covered tiles, tiles saved while
  shown appear (a managed set filled by POSTs while in view), 404 / broken
  body / 503 / no connection / slow (12 s) tiles: no page error; over a 404
  the loaded ancestor stays drawn (map detail measured in the screenshot,
  zoomed in from zoom 13), 503 and no connection are asked again and get
  the notice, the map pans while tiles are slow. Mutants: no coverage check, a 404 as an empty tile,
  no refresh, no token.
- `t4_fallbacks` - `--disable-3d-apis`, each vendored file blocked (404:
  the row names the file and "damaged installation", stays pickable), a
  lost context (`WEBGL_lose_context`: notice, the page's grid, restored; not
  restored: made again), an old receiver's state (no `fmt`), an
  openmaptiles schema (no row). Mutants: no WebGL check, no lost handling.
- `t5_switch` - raster / vector / raster ... five times by clicks in
  Layers, light / dark / auto, drive mode's Day / Night: the overlays (the
  station marker) drawn over each, the page's canvas transparent only over
  a vector map, gestures still the page's. Mutant: the theme ignored.
- `t6_shots` - screenshots (`PV/shots/v_*.png`): light, dark, Layers,
  zoomed out, zoom 2 (the world's rows), zoom 19, the edge of an area, the
  phone layout and its Layers sheet, drive mode Night / Day / Layers.
- `t7_paperwork` - the THIRD_PARTY_NOTICES rows and texts against the
  source maps and LICENSE files in the MapLibre 5.24.2 tarball (every
  bundled package named, its version and licence right, its text present
  verbatim) and against `collect-licenses.sh`; every "copied / ported /
  taken / based on / inspired by / source: <URL>" comment in the two files'
  sources accounted for (texts S1 - S9, or a package's own text); the RTL
  plugin's row, text T and checksum; the vendored files = what the page
  loads (no CSS, only the `base` sprite, the READMEs' checksums). Nine
  mutants (a row, a text, a version, a word, collect-licenses, the
  Apache-2.0 text of S6, the plugin's put, a new "copied from" comment, the
  ICU notice).
- Fix round 1 (`t9_*`; each stage seen FAILING on the page as merged at
  3badc559 - `--page base`, `t7 ... --page base` on that commit's files -
  and passing after; a mutant per rule):
  `t9_rtl` (on: plugin loaded from `/vendor/`, Hebrew's lamed at the right
  end, Arabic one run of ink, Latin unchanged, nothing from another host;
  missing: labels as before, the file asked once; mutants `nortl`,
  `rtlnocheck`), `t9_heavy` (poly1m, bomb256, a 64 MiB gzip body with /
  without Content-Encoding in a browser held to 4 GiB: answers within 5 s,
  `vec.big`, idle, an ancestor kept; mutant `nolimit`), `t9_crash`
  (bomb2g: no crash; with `nolimit` the crash and the guarded reload;
  mutant `nolimit,noguard`), `t9_retry` (hidden; 401; more than 512
  missing then the view's tiles saved: all asked again within 12 s and
  drawn; the cap; mutants `hiddenlost`, `missall`, `nocap`, `no401`),
  `t9_ui` (library files not reached / missing: back, pickable, picked
  again draws, the script once; the vector set stored and not reached at
  load, then picked; three losses then picked again, two losses older than
  10 minutes not counted; the keyboard - the focus stays on the row, the
  menu not rebuilt; the long credit in five layouts; mutants `liberr`,
  `lostnotime`, `rebuild`, `longcredit`).
- Fix round 2 (`t10_*`; each stage seen FAILING on the page as merged at
  2905bfce - a3e57bf9's section - with `--page base`, and passing after; a
  mutant per rule; the load average printed in every output):
  `t10_guard` as it was then (`PV/t/t10_guard_r2.py`: the review's (a) -
  (e) and N2 sequences for the heartbeat guard; mutants `guardevent`,
  `guardnohb`, `guardsteal` - gone with that guard), `t10_rtl` (the plugin's file gone /
  cut / an HTML page after the library load: all labels there, no 'error';
  broken already at the library load: no plugin, Latin labels there; whole
  again and the map made again: loaded - the page as merged had no check
  to fail there, so that stage is proven by its mutant `rtlnoretry`; the
  file asked once; mutants `rtlurl`, `rtlnocheck`, `nortl`,
  `rtlnoretry`), `t10_misc` (a body cut half-way: asked
  again and drawn; a broken tile and one over the limit: not asked again; no
  WebGL context once: 'err', picked again draws; the row's tip not written
  back, "loading…" on the row picked only, the 404 tip; mutants `cutquiet`,
  `makefail`, `titlewrite`, `loadall`); `m10_stall` (the measurements
  behind round 2's `VEC_GUARD_DEAD`). `t9_rtl_nocheck` gave way to
  `t10_rtl_rtlnocheck`.
- Fix round 3 (each stage seen FAILING on the page as merged at ec29fe3b -
  round 2's section - with `--page base`, and passing after; the load in
  every output): `t10_guard` rebuilt for the strikes guard (`loop`,
  `healthy`, `edge`, `kill`, `pick`, `stall`, `two`, `records`, `storage`,
  `freeze` - see "The crash guard"; base failing: `loop` (G2), `kill` (G1:
  the browser killed after the panning was written to disk, a false trip;
  SIGTERM while dragging, the same), `pick` (G4), `stall` ((d): the reload
  43 s after the close tripped); mutants `strike1`, `nosurvive`,
  `trippick`, `nopagehide`, `noguard`); `t10_rtl again` now meets a
  right-to-left label before the retry (G3, base failing; mutant
  `rtlreq`), `slow` and `never` (G6: base failing - the first draw 10.1 s
  after the pick; mutant `rtlwait`); `t9_crash` reloads at once after each
  crash and expects the guard to hold by the third start.
- Fix H1 (the phone glance) and H2 (no tile server while the list is
  awaited), on f5cc0f39 merged: `t10_guard phone` (above; mutants
  `nohidden`, `hiddenall`); `t11_wait` (a wrapper on the page's
  `WebSocket.onmessage` holds, drops or strips the `offline_maps`
  message; every request to another host is failed by the rig and
  counted): `arrive` (when the list comes), `vector` / `raster` (the set
  stored, the list held 3 s: no request to another host until the set is
  drawn, no notice, no console error), `never` (the provider's first
  layer at 5.0 - 5.2 s, its first request at 5.1 s, `mapState.layer` kept),
  `without` (the list without the set: the first layer at once, 0.08 s),
  `street` (control: 9 requests before the list). Mutant `oldwait` (the
  old `mapLayerKey`): `vector` and `raster` fail with 9 tile requests to
  tile.openstreetmap.org and the notice "Map tiles can't be loaded" at
  0.46 s.
- `t8_cost` - above. Mutant: the camera set at every page frame.
- The raster suites of section 8 (offmap-p's `P/h`: t0, s1 - s8, g_gate),
  copied and pointed at this branch's TEST receiver and page (`PV/rp`; the
  model suites drop the receiver's own `offline_maps` messages, in place of
  a receiver built from main). On the page of fix round 1 (a3e57bf9):
  s1, s3, s8, g_gate, s6 and s5 (each with and without a token) and s7
  pass - s5 with the Offline maps panel closed for its map probe (as the
  downloading side's copy does: the panel covered the point it reads); s2
  passes, but its "3 in flight" mutant (`OFF_INFLIGHT`, section 12's) went
  uncaught in both runs of this round and in a run with the page as merged
  (3badc559) - not this round's change; in phase 1 it was caught on the
  rerun (a timing-dependent mutant). Why (fix round 2, `PV/out/p_s2pace.txt`,
  load 10): the mutant page does put 3 requests in flight whenever the rig
  offers them - 3 with answers held 0.15 s and 1.5 s, the page itself at
  most 2. The rig is what changes with the load: its scenario holds each
  answer 0.15 s of REAL time while the pace (100 ms) runs on the virtual
  clock, which the driver moves 20 ms a step; at load 10 a step took about
  10 ms of real time (52 ms per 100 virtual ms), so a held answer spans
  about 290 virtual ms and three overlap. Once the machine is loaded enough
  that 100 virtual ms take more than 75 ms of real time (the earlier runs
  were at load 30 and more), a held answer spans less than two paces and
  no third request is ever started while two are open - nothing to catch.
  On fix round 2's final page (eab3438d, load 8 - 13,
  `PV/rp/out3`): t0 (the one check by design), s1, s2 (83/0, the "3 in
  flight" mutant caught), s3, s8, g_gate, s6 and s5 (with and without a
  token), s7 pass; s4 as below. Not
  the vector map's: t0 fails one check by design (it asks for a receiver
  WITHOUT offline maps); s4 fails "estimate: the set's bytes / tiles once
  it has tiles" (`offTileBytes`, section 12's; it passed before section 12
  was merged, ea5cc56f). s9 (twin tabs) was not run.
- Fix round 8 of A1 (saved maps used by themselves; the independent
  reviewer's eight bugs on 5a23fdb2, rules in section 6). Scratch
  `PV/r8/t/` (`r1.py`, `r24.py`, `r58.py`; rig `PV/r8/lib/a1.py`, the
  reviewer's ported to my ports; batch `PV/r8/batch.py`), each stage seen
  FAILING on f9d5bf5f first, then passing. The osm provider's sources
  (`tile.openstreetmap.org`, `*.arcgisonline.com`) are answered over REAL
  HTTP by a local stand-in that logs each request's headers (the rig
  continues the request there; a cut connection is failed by the rig):
  `Cache-Control` / `Pragma` are added by the browser's network stack,
  after DevTools' Fetch interception, so only a real hop shows them.
  Every other host failed and counted (0 in every stage).
  - R1 `r1 journey` (Street, Offline maps -> Download a map -> This view
    -> Download, each map-file answer held 1.5 s; Pause at a third, a
    reload, the area's Resume): no saved map in any sample (100 ms)
    until the last tile, the source asked on a pan meanwhile, the saved
    map 0.7 s after the last tile (made ready under the online map); f9d5:
    drawn at 0.2 s with 0 of 18 tiles. `r1 place` (a place found by name:
    a cells area) the same. `r1 second` (a fresh browser, the managed area
    at 37 of 45): the online map; f9d5 and mutant `inc` (areas not
    complete hold): drawn at 0.2 / 0.8 s. `r1 cut_inc` (the source cut, only an
    incomplete area): it is drawn. `r1 cut_raster` (the source cut, an
    incomplete vector area and a complete raster set): the raster set;
    f9d5: the incomplete vector set.
  - R2 - R4 and the amendment (`r24 <stage>`, the Vaduz set): `all403`
    the saved map at once at load, 3 source requests in the next 120 s
    (probes at 15, 45, 105 s), the saved map at all 1,170 samples; f9d5:
    119 requests and the online map between, its probe with no-cache
    headers. `one404` (Satellite, one tile 404, 3 min): never latched, one
    check request (answered: quiet 5 min); f9d5 and mutant `srcdown`
    (the latch on `mapSrcDown` alone): the saved map at 30 s (f9d5: 9
    probes besides, with no-cache headers). `cut`: 3
    probes in 135 s, as before. `pancut` (some tiles drawn, the
    connection cut, a 320 px pan): the saved map in 25 s. `layer`
    (Satellite's host cut, Street picked under the latch): Street's tiles
    asked in 0.07 s; f9d5 and mutant `nokey`: none in 3 s. `twice`
    (outage, recovery, second outage): back 60 s after the source
    returned (one probe step at fails 2), the second outage's first probe
    15.0 s after its latch; f9d5 and mutant `nopace`: due 60 s after.
    `save` (Setup Settings' Save under the latch): dropped, 16 tile
    requests within 1 s; f9d5: still latched, none.
    `cachehalf` (Satellite loaded beside the set, the host cut, the view
    moved half a screen onto the set, latched with the `|down` mark, a
    reload - the probe's centre tile then answered by the browser's
    cache): the saved map at every one of 1,120 samples (50 ms, 60 s), the
    latch kept by the check request (a guard for the new probe: f9d5,
    whose probe never loads an image, passes it). Mutants `fetchprobe` (the probe by
    `fetch`: any answer ends the latch) and `nostore` (the probe with
    `cache: 'no-store'`) fail `all403` (51 requests; the no-cache headers
    logged).
  - R5 `r58 lib` (the first request for maplibre-gl-csp.js cut): the
    saved map drawn by itself 15.7 s after the load, no click; f9d5 and
    mutant `nolib`: never. R6 `r58 gap` (t6 with every /vendor/ answer
    held 3 s, entering the set's view twice): every 50 ms sample and every
    frame the online map or the drawn saved map (the switch about 7.5 s
    after the pan began); f9d5 and mutant `atonce`: 16 frames of the grid /
    an undrawn vector map on the first entry. R7 `r58 state` (13.2 -> 13.0 ->
    12.8 with a state broadcast at 13.0): no switch, no source request;
    `r58 statedl` (a download into another set, a state a second - one of
    two in the 13.0 window - 20 s of slow pan inside the area through z
    13.0 every 2 s): no switch, no source request; f9d5 and mutant
    `ident`: switches (f9d5 also to the set being downloaded); f9d5 and
    `ident` fail `r58 state` too (a switch and 6 source requests). R8 `r58 trip` (the guard's verdict as two
    failed loads leave it, 66 s later): the row reads "failed to draw"
    with its title; the source cut: "No internet" names the set; picked
    and survived: both gone; f9d5 and mutant `norow`: the plain row.
  - The suites after (load 2 - 5): t13_auto 34/3, the 3 in two parts
    whose checks met the new rules, adapted and rerun 7/0 (`two`: the order judged at the next load, once the
    managed set is counted - the set drawn is now kept while it holds the
    view; `crash`: a strike counts when the map is made ready under the
    online map, `mapAuto.prep`), t10_guard 48/0, t11_wait 6/0, t12_badge
    6/0, t12_src 20/0, s1 15/0, s3 33/0, s4 97/0, `theme_palette.py
    --check` OK. s2 75/8: the same 8 on f9d5bf5f - its expected wording of
    the raster download's messages, changed by the texts round, not by
    this one.
- Order 9, the online vector map (2026-12-19; design and rules in map.md
  "Online vector map"). Its own MapLibre map (`vto`, `#map-vto`, protocol
  `kvto`) beside the saved one, so a switch between the two in either
  direction never waits for a style. Scratch `PV/r8/t/r9.py` (stand-in
  `PV/r8/lib/vts.py` on real HTTP with the real VersaTiles style, fonts
  and sprite; rig `vt9.py`; batch `batch9.py`; mutants `lib/mut9.py`).
  On this page every stage passes (journey 14, credit 3, host lock 9,
  429 6, bad styles 10, cut 5, enter 2, leave 2, saved maps 2, hidden 5,
  guard 3, server field 3, zoom 1, no WebGL 1); on b30f37d7 every one
  fails (its only pass: a stored `vt:dark` falls back to Street); the
  mutants (no host lock, no lock in the style check, no 429 stop,
  `cache: 'no-store'`, no limits, no fallback, no trip, no quiet way back)
  each fail their stage. Suites after: t13_auto 37/0, t10_guard 48/0,
  t11_wait 6/0, t12_badge 6/0, t12_src 20/0, s1 15/0, s3 33/0, s2 75/8
  (the same 8 as before), s4 96/1 - "estimate: the set's bytes / tiles"
  fails on b30f37d7 too (the check reads the state 0.2 - 0.3 s before
  its broadcast arrives); `theme_palette.py --check` OK.
- Fix round 9 of the online vector map (2026-12-19; rules in map.md
  "Online vector map", section 6 above and the crash guard in this
  section). Scratch `PV/r9v` (the reviewer's rig moved to my ports; the
  stand-in `lib/vts.py` sends `no-store` - the real tiles' `max-age=21600`
  would answer a later case from an earlier one's cache - and serves a
  sparse tile and renamed layers; `t/r9.py <page> <test>`: a fresh browser
  profile per case, and every case checks its requests arrived; mutants
  `t/mkmut.py`). On this page 76 of 77 cases pass; on ca5ce3ff 49
  fail - each fix's cases among them:
  - R9-1 redirects (302 / 307 to another origin, 302 to the receiver,
    for the style, tiles, fonts, sprite): ca5ce3ff sent 5 - 18 requests
    on to the other origin or the receiver (the receiver's: logged by the
    rig's interception of what the browser really sent), now none.
  - R9-2 not answering (style 503, everything 429 + Retry-After 3600,
    tiles 429, style or tiles never answered; a saved area holding part of
    the view, nothing saved, Vector dark with Stadia's Dark): a map on
    screen in 1.5 - 22 s (the time-outs 15 / 20 s), "no answer" on the
    row, the badge tip "<server> doesn't answer; ...", at most 1 request
    in the next 20 s; ca5ce3ff: none in 36 s. The way back from Street:
    24 s after the server answers, its first frame drawn, no grid frame.
  - R9-4 pauses: 5 tiles all 429 - one pause of 30 s (ca5ce3ff: 470 s,
    step 5); Retry-After 5 - bursts [5, 1, 1, 1, 1] (ca5ce3ff [5, 5, 5,
    5, 5]); a 429 without CORS - 8 requests in 150 s (ca5ce3ff 52); a 429 with a
    Retry-After date already gone: a 30 s pause (ca5ce3ff: 100 requests in 20 s; before this fix 16,305).
  - R9-3 fonts 500 / never answered / sprite 500: the tiles drawn within
    1.1 - 9.5 s (ca5ce3ff: 3 features, stuck); the fonts back: the style's
    font ranges loaded again 4 s later (MapLibre draws labels with a local
    font meanwhile, so the test counts the font ranges, not labels).
  - R9-5 rule (c)'s switch, cases A - D: no frame of the grid or of an
    empty saved map (ca5ce3ff: 1 - 4 grid frames, 3 - 5 empty ones).
  - R9-6 the trip kept: loads 4 and 7 Street, "failed to draw" (ca5ce3ff:
    Vector started again); a pick: one try.
  - R9-7 the quiet per tile: the saved map 60 s after the cut (ca5ce3ff:
    not in 100 s). NOT the 35 s asked: with at most one check a minute,
    a cut right after an answered check waits for that minute (see the
    hand-back).
  - R9-8 the retry timer after an outage, Use saved maps off: 0 calls/s
    and no timer without a time (ca5ce3ff: 239 calls/s, 17,734 such
    timers in 40 s).
  - R9-9 leaving to a view the saved map holds none of: the online map
    7 ms later (ca5ce3ff 2,833 ms); a view it still holds part of: kept
    until the online map drew.
  - R9-10 a 3,500-character link: 167 characters of HTML, all credits and
    the server's name; R9-11 `blob:` addresses, `%2e%2e`, `%5c`, a GIF
    as the sprite: refused (ca5ce3ff accepted them or fetched
    `/assets/0-255.pbf`); R9-12 a sparse tile (one layer of data) not
    refused (ca5ce3ff refused it), renamed layers still refused; R9-13
    the label; @2x sprite at devicePixelRatio 2: drawn.
  - R9-14 several tabs: four tabs 5 s apart (tiles never answered, cut,
    redirected; the saved map's tiles held 25 s, picked and by rule (b)),
    one reloaded: none trips (ca5ce3ff: tab 3 tripped where the tiles
    were held; cut and redirected tiles did not trip there either);
    healthy tab + two crashes, crash-close-crash, reload storms: as asked;
    the same without Web Locks (the heartbeat).
  Mutants, each failing its cases: redirects followed, no "not
  answering" from a pause, no Street in place, a step per answer, no
  one-first gate, no count of unreadable answers, no font re-ask, no
  switch hold, no stored trip, the old whole-source quiet, no finite-time
  guard, the saved map kept when it holds nothing, no address limit in
  the credit, no font-path checks, no PNG signature, `blob:` allowed, a
  verdict from one layer, all strikes counted, no Web Lock, aborted
  requests of a leaving page counted. Regression: Order 9's stages pass (the cut stage waits 100 s
  now: the probe's first ask waits for the 30 s pause; r429 found a
  Retry-After date already gone asked again at once - 467 requests -
  now taken as none); round 8's 19 stages, t13_auto 37, t11_wait,
  t12_badge, t12_src, s1, s3 pass; t10_guard 47 / 1 - its "a third page
  made while two still load trips" is the cost R9-14 removes; s4 96 / 1
  (the estimate case, flaky on b30f37d7 too).
- Fix round 10 (2026-12-19; each point reproduced by the coordinator on
  ab7345a7, again here on 69ef5bb9 - scratch `PV/r9v/t/r9.py`, cases
  `atonce mark probe steps badge mixed`):
  - R10-1 the guard's strikes under a key per page (above). 2, 4 and 8
    tabs whose starts wait (the saved map's: Street + Use saved maps, the
    receiver's tiles held 25 s; the online map's: its tiles never
    answered), all closed in the same instant (`Page.close` from threads
    behind one barrier), 5 times each, both guards: the next tab never
    trips and finds no strike of theirs. 69ef5bb9 (2 times each): 4 and 8
    tabs trip every time; 2 tabs leave a strike of a page that ended in
    order (`n=2`, one other), waiting to count with the next. Pages of
    69ef5bb9 and of this page open together, waiting, two reloaded: no
    trip; a crash of each (both orders): the next tab trips. Round 9's
    tab cases (healthy tab + two crashes, crash - close - crash, reload
    storms, with and without Web Locks) pass as before.
  - R10-2 the `|down` mark names its source: Street cut in one tab, then
    a Vector tab - not latched at load, no "no answer", 0 Street tiles
    when it leaves the area (69ef5bb9: latched, "no answer", 24 Street
    tiles); the same source still cut at the next load: latched at once.
  - R10-3 the source back but for the first tile the probe asks (404):
    the online map 43 s later (69ef5bb9: that tile asked at 12, 42 and
    102 s, nothing else, still latched after 200 s).
  - R10-4 a drag out of the area in 12 steps, tiles after 2.5 s: from the
    first frame where the saved map holds none of the view (583 ms), the
    online map drawn and the badge "Online map" (69ef5bb9: the map was
    already the online one from that frame - 633 ms - but the badge said
    "Offline map" for 45 more frames, 3.8 s).
  - R10-5 rule (c)'s quiet switch, Vector and Street: the badge Online
    map -> Offline map (69ef5bb9: "No internet" for 2 and 5 frames
    between).
  - `quiet.t12_35s` limit 70 s ("up to a minute after an answered
    check"): passes. All 94 cases pass; mutants (each fails its case):
    the own strike not removed at the page's end, any `|down` mark
    latching, the probe on the first failed tile, the badge damped on the
    way back, the badge changing while a saved map is made ready; round
    9's guard mutants (all strikes counted, no Web Lock, no stored trip)
    still fail theirs. Regression (load 10 - 34 from
    another job's build): Order 9's stages, round 8's 19, t13_auto 37,
    t10_guard 48 (its "third page" case now expects no trip), t11_wait,
    t12_badge, t12_src, s1, s3, s4 97 pass; the stages that read the
    shared record or the mark's old form (the Order 9 guard stage, t13_auto,
    t10_guard, r24 cachehalf) read the per-page keys and `|down|<source>`.
- Fix round 11 (2026-12-19; the independent reviewer's before / after
  runs of round 9 on a slow or flaky link - the mobile case; rules in
  map.md "Online vector map"). Scratch `PV/r9v/t11/`: `a_slow.py` (case
  A: the page loaded on Street, the Vector row clicked; the stand-in
  sends every answer through one budget of bytes a second, gzip as the
  real server, `no-store`; or a kind's bodies in 20 pieces over n s),
  `r11.py` (cases B - H and the small rules), `mkmut11.py`; the stand-in
  got the reviewer's rate / trickle / nocors404 / gzip options. Whole =
  Vector drawn, every tile of the view loaded, no font or sprite file
  waiting, the 126 icons in the map. Same rig, the page swapped:

  | case | round-5 page (3d3b2af6) | this page (two runs, then the final page) | dd146416 |
  |---|---|---|---|
  | 8 kB/s | 48.7 s, 11 requests | 49.8 / 48.7 / 48.7 s, 11 | not in 240 s; 45 requests, 26 cut off (633 kB) |
  | 15 kB/s | 26.6 s, 11 | 27.4 / 25.5 / 25.6 s, 11 | not in 240 s; 100, 36 cut off (1,004 kB) |
  | 30 kB/s | 13.5 s, 11 | 15.1 / 13.5 / 13.6 s, 11 | 14.7 s; 14, 1 cut off |
  | tiles in 25 s | 25.5 s, 11 | 27.5 / 25.6 / 25.5 s, 11 | not in 240 s; 8 cut off (291 kB) |
  | sprite in 12 s | 12.5 s, 11 | 13.3 / 12.7 / 12.8 s, 11 | not in 240 s; 23, 14 cut off (675 kB) |
  | 30 kB/s, the sprite picture 500 twice, a font file 500 once | 15.7 s, 14; tiles asked again 0; picture asked 3 | 13.1 / 14.0 / 13.7 s, 14 / 15 / 15; 0; 3 | 25.8 s, 26; 7 tiles again; picture 4 |

  At most 1.12 x the round-5 page's time (one run at 30 kB/s; the rest
  1.08 or less) and 1.07 x its requests (15 for 14: a font range the
  server does not have, 404, asked again after the refresh - not kept);
  nothing cut on this page.
  Cases (`r11.py`; this page passes all 19, dd146416 fails 17 - the CORS
  control of E and "a silent server is noticed" pass on both):
  - B one tile request of the view hangs once: Vector stays, that tile
    asked again 22 s later (20 s of silence, the check answered, 2 s) and
    drawn (dd146416: Street from +21 s). B2 the tile never answered: Vector
    with that hole for 90 s, never Street, the tile asked at 22, 46, 74,
    110 s. B3 the style's first request never answered: no Street, Vector
    at 21 s (the check answered, the style asked again 5 s later;
    dd146416: Street from 15 s).
  - C every answer 429 + Retry-After 5 / 14 s: Street at 30 s, the row
    "busy", the badge tip "<server> is busy; ..." (dd146416: the grid, the
    row "loading…", for good).
  - D the connection cut for 3 s while dragging: no pause, nothing stored,
    never Street, Vector whole 1.7 - 3.5 s after the network (dd146416:
    Street, a pause stored, whole after 28 s).
  - E a regional server whose 404s carry no CORS header, the view at the
    region's edge: Vector on screen 100 % of 120 s, the holes asked at
    their own pace, a check each (dd146416: 7 %, the saved map in its
    place).
  - F one 503 + Retry-After 3600: Street, the row "busy" with "until
    HH:MM", the badge tip likewise; a click on the row: ONE style request,
    Vector drawn 5 s later, the pause gone (dd146416: nothing asked).
    Retry-After 86400, a stored pause 5 h ahead, one in 2099: at most
    3600 s. In a pause the other Vector layer picked says "busy" at once.
  - G every tile redirected within the origin: "can't be used", "The
    server's address redirects; Street is shown.", no pause, nothing
    asked in the next 30 s, the Setup message.
  - H the network gone for good with Vector drawn: Street at 15.8 -
    20.5 s, its first frame with all 16 of its tiles (Street's tiles
    answered after 1.2 s; dd146416: 3 frames of the grid), no frame of
    Vector with the grid notice over it.
  - The server silent from the load: Street at 23 s, "no answer" (15 s
    time-out + 8 s check). The network gone with Vector drawn: Street
    after 15.8 s, no pause; the `online` event: Vector 0.5 s later.
  - R11-6: another server saved after a trip - asked afresh; control and
    bidi characters gone from the credit; no `tryTh`; the notice and the
    badge tip unchanged through rule (c)'s quiet switch (dd146416: the
    notice for 2 frames).
  Mutants (each fails its case): a limit on the whole answer's time (A,
  tiles in 25 s: never whole, 18 cut off), one timed-out request = no
  answer (B3; B and B2 cannot see it - the next answer clears it within
  the 15 s wait; it hid behind the check's callbacks running before the
  answer cleared "no answer", now the other way round), a failed
  connection = a pause (D), the refresh asking the
  server again (A, late files: 6 tiles asked again), Street at once with
  something drawn (D), Street drawn over Vector at once (H: 4 grid
  frames), the click asking nothing (F), a redirect = no answer (G), the
  stored pause believed up to 24 h (F cap), the guard's trip for every
  server, repeated short pauses never "doesn't answer" (C).
  Expectations changed for the new rule: round 9's `hold.*` cases - a
  429 / 503 pause shows "busy" ("<server> is busy; ..."), not "no
  answer"; `hold.t_hang_*` (tiles that never answer while the style
  does) waits 62 s, not 36 - holes until 30 s after the first time-out -;
  Order 9's `cut` stage - the probe 3 s after, doubling (was "at least
  14 s apart"); `tabs.vto_vt_redir` - a redirect makes the layer "can't
  be used" at once (no map waiting), so its precondition is that state.
  Found by the regression and fixed: the latch ended by itself when a
  pause had less than 15 s left - the online map was made ready while its
  requests still waited, gave way after 10 s and the grid showed
  (`back.s503_b`): it ends on an answer now; counting every request's
  bytes kept a font file that never answers waiting while the tiles came
  (`files.glyphs_hang`, labels after 13 s): only bytes of requests sent
  before it count; the server in the strikes' set id lost the strikes of
  pages before (`mixed.vto_crash`): `online:<th>` counts too; a look
  again was two requests (the probe and a check after its failure): no
  check while the server is known not to answer.
  The check is a CORS request, not the no-cors one the rule named:
  Chromium refuses `fetch(u, {mode: 'no-cors', redirect: 'manual'})` at
  once (a TypeError in 2 ms against a healthy server; `redirect: 'error'`
  too); only `follow` works in no-cors, and following a redirect is what
  the host lock forbids (`t11/nocors.py`). A CORS GET with no custom
  header needs no preflight; its headers decide, the body is not read.
  Regression on the final page: the 19 cases; my round-9/10 file 94 / 94
  (the four found above failed on the page before their fixes); Order
  9's 13 stages; round 8's batch (`r1 place` fails its first, un-reset run as it
  did on round 10's regression); t13_auto 37, t10_guard 48, t11_wait 6,
  t12_badge 6, t12_src 20, s1 15, s3 33, s4 97 (s2, not on the list,
  75 / 8 failed as on rounds 9 and 10); palette OK; every mutant again.
- Fix round 12 (2026-12-19; the coordinator's acceptance of round 11:
  one zoom step with the connection gone put Street over a fully drawn
  map at once). "Something drawn" now means ON SCREEN (`vtoViewHas`): a
  loaded tile of the main source overlapping the view at its tile zoom
  or 10 levels up / 3 down (what MapLibre draws in place of missing
  tiles). Round 11 looked only at the view's own addresses at the new
  level - none loaded after a zoom step - and at the state of the last
  ask: past the source's deepest level (z14) MapLibre asks the same
  address again, the failed re-ask wiped "loaded". Each tile now records
  its level and place when it loads (`got`, kept). The badge and the
  notice keep their state while Street is made ready under Vector
  (`mapAuto.fprep`) - no "No internet" frames before Street.
  Cases (`r11.py`, the connection cut by the stand-in, every tile request
  failing counted at the stand-in, Street tiles at DevTools Fetch;
  0d053b99 / this page): one zoom step in (z13 -> z14 tiles): Street at
  0.5 s, 24 Street tiles / Vector for 15.3 s, 0 Street tiles, Street
  then; one step out (z14 -> z13): 0.6 s,
  12 tiles / 15.5 s, 0; two steps out (z14 -> z12): 1.1 s, 21 tiles /
  15.5 s, 0; a zoom and two drags: 1.9 s, 35 tiles / 15.6 s, 0; a 3 s
  cut with a zoom and a drag: Street, 30 Street tiles / never
  Street, 0 tiles, Vector whole 0.6 s after the network; a pause of 1 h
  (503 + Retry-After 3600 to the new level's tiles) with a zoom step:
  Street / the map stays 25 s, 0 Street tiles; tiles hanging from the
  load ((b)[i] at 50 s): 2 frames "No internet" and the notice / none.
  Controls, pass on both: the cut, then a jump 40 tiles away - Street
  0.3 s; a jump 6 tiles away, inside the landcover tile loaded but
  outside the main source's - 0.3 s; the pause, then a jump - 0.3 s.
  Mutants: round 11's `vtoViewHas` back (zoom in and zoom + drag:
  Street at once), every source counted (the near jump: Street after 15
  s, landcover alone kept an empty-looking map), the badge not held
  while Street is made ready ("No internet" 2 frames).
  Regression on the final page: round 11's 19 cases and these 10; all
  14 mutants; my round-9/10 file 94 / 94; Order 9's 13 stages; t13_auto
  37, t12_badge 6, t12_src 20; palette OK.
- Fix round 13 (2026-12-19; the reviewer's re-runs of round 11 and the
  coordinator's regression of round 12). Cases in `r11.py` (193102c2 /
  this page):
  - R13-1 the click on a "busy" row when the pause began at the tiles
    (429 + Retry-After 600 after a drag): the view's tile was queued
    already, `vtoAsk` returned at `t.busy` and `vto.uBusy` stayed set -
    0 requests on each click / the queued request goes now as the
    user's: 1 request (429, the pause goes on), then with the server
    healthy a second click: Vector drawn.
  - R13-2 404s without CORS at the region's edge, one look outside: at
    the first pause's end MapLibre's requests still queued for the tiles
    outside were sent, failed, a second pause (60 s), stored / no pause
    after the return, nothing outside asked, the pan inside whole at
    once. After a pause, until a readable answer, a queued tile the view
    does not need waits (`vtoInView`, `j.tile` - the probe's too); a
    retry the view does not need when due is forgotten (a column
    answering 500, the view moved off: asked again 0 times in 44 s); an
    address that failed unreadably counts once (`vto.nfS`); a guessed
    pause is 30 s, never doubled, never stored (`VTO_GUESS`).
  - R13-3 a pause of 10 min with 2 of 4 view tiles drawn: row '' / "busy",
    "The server is busy until HH:MM." (no new string).
  - R13-4 one tile, or one font file, redirected once: both rows "can't
    be used", Street / a hole (the font: the labels drawn as when it
    fails), that address asked once, rows ''; every tile redirected:
    Street at once, both rows / Street at 30 s (rule (b)[i]), the chosen
    row "can't be used" with the redirect tip, the other ''.
  - R13-5 a 110 s outage: Vector back 81.6 s after the server / 45 s
    (looks 3 s doubling to 60 s; the style's retry too).
  - R13-6 tiles 429 + Retry-After 3600 after a zoom step (the old level
    on screen): Vector with holes for the hour / Street 14.4 s after the
    pause began, 0 requests meanwhile, "busy until HH:MM", a click: Vector;
    the view whole: Vector through the pause (both pages).
  - R13-7 every answer without CORS (the check too) and two zoom steps and
    a drag: after `dead`, only the looks (2 requests in 15 s, 5 in 150 s,
    at 1.6, 7.9, 20.2, 44.5, 92.7 s); a 3 s cut with a zoom: never Street,
    whole 0.5 s after the connection.
  Changed expectations: round 12's `Z.pause_zoom` (a 1 h pause after a
  zoom: the map stayed) - now Street after 15 s (R13-6); round 11's `G`
  redirects the STYLE (every tile redirected is `R13.redir_all`, R13-4);
  `tabs.vto_vt_redir` (tiles redirected) - the map starts again, its
  round-11 precondition (both layers unusable) only for rounds 11 / 12;
  `Z.cut3` - whole within 10 s after the connection (R13-7; 0.5 s).
  Mutants (each fails its case): the click not taking a queued request
  over (R13-1), queued tiles outside the view sent after a pause (R13-2
  (a)), any redirect unusable (R13-4), requests other than the looks
  while dead (R13-7: 17 in 15 s), a long pause with something on screen
  keeping its holes (R13-6). Retries asked whatever the view (R13-2 (a))
  survives: MapLibre itself does not ask again, on `refreshTiles`, a tile
  it no longer has in view - the filter is a second guard.
  Regression on the final page: `r11.py` 40 / 40 (G after its change);
  20 mutants, 19 killed; my round-9/10 file 94 / 94 (the redirect tabs
  case after its change); Order 9's 13 stages; t13_auto 37, t12_badge 6,
  t10_guard 48, t12_src 20; palette OK; `pace.nocors` (429 without CORS)
  8 tile requests in 150 s (limit 20).
- Order 14 / 15 (2026-12-20; the user: one online row "Vector", the
  light / dark control renamed "Vector Style", always shown, deciding the
  colours of the online Vector layer and of the saved vector maps - map.md
  "Online vector map"). Cases in scratch `PV/r9v/t11/r14.py` (fresh
  profiles; colours measured on screen - the map's middle in a screenshot
  - and in the map's own `background` paint):
  - Journey, nothing saved in the receiver: Base map Street, Satellite,
    Vector, Vector Style, Use saved maps (no Vector dark); Vector light
    (pixels 223, `rgb(248,244,240)`); Dark in place: pixels 51,
    `rgb(40,39,37)`, 0 grid frames, no one-colour frame in 55
    screenshots, 1 request (the dark style); reload: dark; Auto: light.
  - The Vaduz set saved: its row picked follows Light / Dark / Auto (232 /
    49 / 232, 0 grid frames); Vector over the area (the set drawn by
    itself) dark, outside the area the online layer dark; drive mode
    Night under Auto: both dark, Day: light.
  - A stored `vt:dark` (Vector Style Auto): Vector, Vector Style Dark,
    drawn dark - also when an older page writes it again; with Light
    stored: Light stays.
  - One style that can't be used (not JSON): under it the row "can't be
    used; Street is shown."; the other style picked draws (both ways).
  - The server cut (Stadia): Dark in force -> Stadia's Dark in Vector's
    place, Light -> Street; over the saved area the set drawn dark.
  - Order 15, the verdict afresh at a style change (`mapSrcKey` names the
    style; `vtoThemeTry`): (a) the server cut with Light, Street and "no
    answer", healthy again, Dark clicked 12 s before the next look: the
    first request 0.55 s after the click, Vector dark drawn at 1.3 s, the
    row '' (ff0df7a9: nothing asked until the look, 11.5 s); (b) the
    server still cut: one try, then Stadia's Dark and "no answer" again,
    3 requests in 15 s (the try and the looks); (c) a pause (429 +
    Retry-After 600), Dark clicked: still "busy", 0 requests in 12 s.
  Not run for these orders (the user tests the page): the regression
  suites and mutants.

## 12. Vector maps: page notes - downloading

The page side of 9.8 (2026-12-16): the panel's **Download a map** part,
the place search, the engine that reads the VersaTiles file. Code: the
OFFLINE MAPS section of `kraken_doa.html`, subsection "vector maps:
Download a map" (`ov*`, `offCellsLib` / `offCellsPick` / `offCellsFrom`,
`offVecCfg`, `offGeoUrl` / `offGeoSlot`), small branches in the raster
run's functions (`offGo`, `offResume`, `offOnToken`, `offRunSave`,
`offResumeAfterLoad`, `offRunHtml`, `offListHtml`, `offClick`, `offDraw`,
`offOnState`) and two globals (`offVec`, `offCellsAt`).

### 12.1 What the user sees

- **Download a map** (only when the state has `max_cells` - an older
  receiver gets no part and no error): **This view** (a rectangle area
  of the view, frozen per zoom as Save this view does), or a place typed
  and **Find** / Enter. Results: name, what it is (country, state, town
  ...), the address; under them the credit "Places: Nominatim · ©
  OpenStreetMap contributors" (another geocoder: its host). Picking one
  draws its outline on the map and fits the view to it - on the round
  world (`offCellsLib`'s `span`: the longest stretch of longitude the
  outline leaves empty is its outside), so New Zealand with the Chathams
  is centred near 180°, not on a world view centred on 0° (the page's
  map shows any longitude in its middle). The keyboard focus goes to the
  pick's Clear button (the result list is gone), after Clear to the place
  box, after Download to the run's Pause - each only if the focus is still
  where the click left it (that control, or nothing once its row was made
  again): the receiver's answer to Download can come seconds later, and a
  user who has moved on - typing the next place - keeps the focus (round 2:
  Enter in the place box paused the run).
- A place whose outer rings are more than 250 km apart (bounding boxes)
  lists its **parts**, largest first, each with its area (spherical, km²)
  and a tick; parts under 100 km² (and past the 8th) are ONE row "n small
  parts" with one tick. Ticked at first: parts of at least 1 % of the
  largest. Germany (8 rings, islands near the coast) is one place; New
  Zealand lists its main islands, the Chathams and the Kermadecs. A result
  without an outline (a point, or an outline over 200,000 points): its
  bounding box, said so.
- **A ring that runs around a pole** (its walk does not come back to its
  first longitude: it ends 360° away - 0, 90, 180, -90 at 70° N; an
  Arctic sea given as one ring) is not a closed area on this map: the
  pick is refused, nothing drawn, no Download - "<name> can't be
  downloaded by outline - use This view". A place of several parts says
  "A ticked part can't be downloaded by outline - untick it or use This
  view": the parts are the place's
  own rows, so one part around a pole can be unticked and the rest saved
  (chosen over dropping that ring silently, which would save less than the
  place named, and over refusing the whole place, which would refuse a
  place for one odd part). Antarctica as the geocoders give it (its seam
  drawn along ±180 down to the pole) comes back to its first longitude
  and is kept (12.3, `outline`). So does a ring that goes once round and
  is closed along ±180 without going to the pole (`... 150, -180` with
  its last edge from 180 to -180: both ends on ±180, taken as given): the
  polygon it gives in plain longitude / latitude - GeoJSON's own reading -
  is the strip between its line and that edge, drawn and saved as such
  (outline and cells agree; s17's control).
- **Detail**: zoom 6 - 14, each "Zoom z · N tiles · about X MB" (`≈` for
  an estimate); the default is the deepest that fits the tile limit and
  the free space, worked out again as the sizes come in (a detail whose
  size is not known yet does not count as fitting while the receiver
  reports its free space); a detail the user picked stays picked, also
  when parts are ticked, until another place or view is picked. The name
  typed for the area is kept through a recount (ticking a part). Under
  it: "Exact size" (summed from the blocks' tile indexes, 12.5) or
  "Estimated size" (the source's size index), the map's date, the free
  space. Download
  is disabled with the reason when the area has more than
  `max_vector_area_tiles` tiles or more than the free space (the size ×
  1.12: stored gzip is 6 - 12 % more than the file's Brotli; shown
  "about" × 1.09).
- The run is the raster run's panel ("Downloading: name", progress,
  Pause / Resume / Cancel, Resume after a reload). A saved vector area's
  row says "map of <date>"; an unfinished one has Resume. The file at the
  source changed during the run (a 206 with another file identity - 12.4 -
  or a 412): paused, "The map source changed - Resume downloads the rest"
  (the tiles saved so far stay). Everything the page and its worker kept of the old file
  goes at that moment; Resume opens the file again and plans from the
  changed file's own tile indexes, also without a reload. (One area can then hold tiles
  of two versions of a dated file; a dated file is not expected to change,
  and its date stays the area's.) After a reload of the tab while paused,
  its own area offers Resume at once: the tab keeps, with its `who`, when
  it last asked the receiver for each set (sessionStorage), so the
  receiver's `active` (15 s) is known to be its own - before, the row said
  "being saved" with no Resume until the receiver's mark lapsed, 15 s
  after the last request (s10 reloadpaused: 11.9 s after the reload on
  the old page, 0.4 s now). Stopped because
  the source no longer lists the area's file: the sentence names the newer
  map and offers **Download again** (asks first, then deletes the area and
  makes it again from its own cells with the newest file).
- **A Resume that meets a changed file** pauses once more: Resume opens
  the file again (its header), and the header's identity is compared with
  the file as this tab knew it - another one is the same "changed" pause
  (everything kept of the old file goes); the next Resume goes on from the
  changed file. Nothing saved is taken back by a "changed" pause: the
  tiles saved before it stay in the area (12.4 says which of them can be
  of the changed file under a host that tags only some answers).
- **A file changed while the tab was closed** (or in another tab): a new
  tab knows no identity of the file the area was begun from (identities
  are kept for the session; the receiver keeps the file's name and date,
  not its identity), so its Resume goes on from the file as the source
  serves it now, with no sentence, and the row still says the map date
  the area was begun with - the date is the catalog's date of the file
  NAME, which the source did not change. Not worked around: a dated file
  is not expected to change (the default source never does), and storing
  identities across sessions would only move the question to a tab that
  never saw the file.
- **The run's count** ("n of N tiles saved", raster and vector runs):
  the receiver's own figure, or more - the figure last taken while none of
  the run's posts was out (it holds every post before it) plus the tiles
  of the posts answered since. A figure taken while a post is out may or
  may not hold that post: it only raises the count. Before round 3 the
  page took the receiver's figure (state message) and then added the
  post's tiles when its answer came after that message - counted twice
  ("574 of 1,016" with 287 in the receiver; a paused run 84 of 141 above
  its row's 47 of 141). While a set is counting its figures are partial
  and only raise the count.
- A set sent with `"counting": true` (9.4: a receiver just started; any
  set, raster too): "counting tiles…" in place of its tiles and bytes,
  "counting…" in place of its areas' x of y, no Resume offered for them
  (this page's own run, while it runs or is paused, keeps its line - one
  that has ended does not: round 2 found Resume offered on the low count
  after the reloaded page's own run had finished during the count), and
  `offTileBytes` ignores its counts meanwhile. Tested in s8 against the
  model (its mutant: "22 of 45" + Resume) and in s16 against the TEST
  receiver (12.6). "counting… · saving (above)" is that area's row while
  this page's own run saves it: the receiver's figure for it is not known
  yet (counting…), the run's own line in the panel above gives the run's
  count.
- The outline of a saved cells area on the map: the boundary of its cells
  (`ovCellsOutline`, from `GET maptiles_area` once per area and creation
  time, `offCellsAt`; a GET that fails is made again after 1, 2, 4 ... 60
  s, at most 12 times, while the area exists); a rectangle area keeps its
  rectangle. **Show** on a cells area fits the view to its cells' extent
  on the round world (its rectangle can span the whole width for a place
  across 180°); until its cells are known, to the rectangle.
- Setup Settings -> Map: **Map download source** (named Vector map
  source until 2026-12-19, beside the online map's server; a catalog `.json` or one
  `.versatiles` file; empty = download.versatiles.org) and **Place
  search** (a Nominatim-compatible `/search` address; empty = Nominatim's),
  per browser in localStorage `kraken_offmap_src` `{cat, geo}`. Refused
  with a sentence: not http(s), a user name in it, a `#` (a fragment: the
  query would go after it), plain http to another host from the https
  page (mixed content), the catalog on a host of the gate's forbidden
  list. Every geocoder request (the place search and the map search) is
  built with `URL` / `searchParams` (`offGeoQuery`): the address's own
  query kept, the fragment of an address stored before dropped. The
  geocoder is not under the forbidden list (Nominatim's own host is on
  it, for tiles).

### 12.2 Cells from an outline (`offCellsLib`)

A pure function of `(rings, z, max_cells)`, self-contained (its text is
also run in the worker), node-testable: `offCellsPick` -> `{c, cells}`,
`offCellsFrom` -> cells.

- Rings -> segments in normalised Web Mercator (latitudes cut at
  85.0511287798066°, y clamped to 0..1). The antimeridian rule of 9.8:
  walking the ring, `while (l - prev > 180) l -= 360; while (prev - l >
  180) l += 360` (a difference of exactly 180: as given), except an edge
  with both ends exactly on ±180 (as given). A ring reaching past ±180 is
  added again shifted by ±1 world (cells absolute).
- A quadtree walk from (0, 0, 0): a square no edge meets (the OPEN square:
  projections overlap strictly on x, y and the segment's normal) is all in
  or all out by the even-odd test of its centre; one an edge meets is split
  down to zoom c; four children all in -> the parent. Stops as soon as
  more than `max` cells are out. Tried at c = z, z - 1, ... the first that
  fits wins; sorted c, y, x.
- Open squares: a tile that only shares a side or a corner with the
  outline is not touched, so a box on tile lines gives exactly its tiles.
  An outline with no inside at all (wholly beyond the Mercator limit, cut
  onto the top / bottom edge) touches no open square: then closed squares
  count (a tie either way in the contract's terms) - it still gives an
  area.
- The worker computes the cells for every c from 0 to 14 at once
  (`cells` op); each detail z takes the largest c <= z that fits. Rings
  come as `[[lon, lat], ...]` or flat (a Float64Array lon, lat, ...: the
  place search's, from the worker's `geo`).
- `span(S)`: the extent of segments on the round world - 4,096 bins of
  longitude marked along each segment, the longest empty run of bins is
  the outside, the extent the rest, refined to the points -> `{x0, x1, y0,
  y1}` with x0 in [0, 1) and x1 - x0 <= 1. Used to fit the view to a
  pick (`ovFitView`) and to a saved cells area on Show.
- Measured (node 12, this machine under load, one c): Germany 52 ms (c
  11, 279 cells, 233,312 tiles), New Zealand 27 ms (c 11, 511 cells,
  209,234 tiles), Liechtenstein 1 ms (c 14, 39 cells, 141 tiles) - the
  numbers of the reference check (`outline_ref.py`) exactly; 400 random
  outlines at most 7 ms each.

### 12.3 The engine

- **The worker** (`ovWorkerMain`, made from the function's text with
  `offCellsLib`'s before it): `import()` of the absolute
  `/vendor/brotli/decode.js` (Google's decoder, unchanged). Ops: `br`
  (metadata), `bi` (a file's block index: unpacked, every entry checked,
  sorted by level / row / column, handed back as two typed arrays - the
  page looks a block up by halving, `ovBlockTab`, no Map of 262,144
  objects on its thread), `idx` (a block's tile index, exactly n × 12
  bytes, kept in the worker: LRU 96 MB, keyed by the file's identity -
  address, total, ETag, 12.4 - and the block), `forget` (a changed file's
  tile indexes dropped),
  `size` (present tiles and bytes in rectangles), `plan` (from the
  receiver's bits: no-tile marks, tiles set aside, the ranges), `tiles`
  (unpack, check, gzip - in pieces, below), `cells`, and for the place
  search `geo` (the geocoder's JSON parsed, the rings as Float64Arrays),
  `parts` (the rings grouped, sorted by their south edge: pairs only
  within 2.3° of latitude, no loop over every pair) and `outline` (the
  outline drawn: levels of detail, below, and its extent). Only `br`,
  `bi`, `idx` and `tiles` wait for the decoder's import; the place
  search's ops and `cells` / `size` / `plan` do not (s11 under a load of
  45 - 50: the import took long enough that a search waiting for it was
  not answered in 30 s). **A decoder that does not load** (the worker
  made while the receiver was away - a place search makes one: it needs
  the worker, not the receiver): the worker tells the page (`{dec: 0}`;
  the import is not tried again inside a worker), and the next job that
  needs the decoder ends that worker and makes a new one (`ovWRenew`: the
  jobs that can be sent again go to it, a run's jobs answer "no decoder")
  - at most once 2 s after the worker was made, doubling to 30 s while it
  keeps failing, reset once a decoder loads: a back-off, not a loop. A
  pick then says "The map decoder didn't load" (the decoder is
  `/vendor/brotli/decode.js`, served by the receiver); in a run a missing decoder is a PAUSE with that
  sentence and "Resume tries again" - never "damaged", never in the
  bad-file memory. Before round 3 the worker was never made again: a pick
  said that sentence until a reload, and a run called a good file
  damaged ("the tile index of zoom 14 can't be read") at every Resume. A
  worker that dies is made again; its jobs fail with "the worker
  stopped".
- **A run's jobs leave the worker at once** when the run ends (Pause,
  Cancel, a stop - `offEnd` -> `ovWFree`): if a job of that run is still
  in the worker, the worker is ended and made again (`ovWRestart`); the
  run's jobs answer "cancelled", the page's other jobs (a pick's cells,
  sizes ... - sent as copies, never with transferred buffers) are sent
  again to the new one. Chosen over a cancel mark looked at between tiles
  because one Brotli stream can't be stopped from outside: the mark would
  still wait for the tile in hand. The price: the worker's cache of tile
  indexes goes with it (read again when needed). Measured (d_bombs, the
  reviewer's file of 100 MiB Brotli bombs at zoom 14, Cancel while a
  tiles job of bombs is in the worker): a place search and a pick have
  their answer and cells 1.4 - 1.5 s after Cancel (load 48 - 54); the
  mutant without the restart 9.9 s; before round 1 the reviewer measured
  224 s. A run left alone stops itself after 16 bombs in a row (below).
- **The Brotli limit**: decode.js has no output limit. The worker swaps
  `self.Int8Array` for a counting wrapper before importing it (the
  decoder allocates its output chunks and window with `new Int8Array(n)`)
  and throws past 2 × the limit + 32 MiB while one stream decodes; the
  output is then checked against the limit (16 MiB a tile, 33 × 65,536 × 4
  bytes a block index, n × 12 a tile index). A 1 GB bomb (a few kB packed)
  is refused in 7.8 s here, in the worker (a bomb ties up the worker, not
  the page's thread). One 100 MiB bomb of the reviewer's: 0.5 s. **Tiles
  refused**: 16 tiles the decoder refuses (they do not unpack within the
  limit, or are not vector tiles) with no good tile between, or 32 in one
  run (`OV_BAD_RUN`) however they are spread, stop the run "The map
  source sent damaged data - try again later" (until round 4 with the
  worker's reason after it: "16 tiles in a row could not be unpacked" /
  "32 of its tiles could not be unpacked"; 12.7). The cap is small on purpose: the real file gives none (s9's
  real run: 18 tiles, none set aside; the stand-ins' fixtures none), and a
  writer that makes a broken tile makes many. Before round 2 a file of 15
  bombs to each good tile was ground through (the reviewer's q_alt2: 675
  bombs in 298 s, then "Resume tries them again" did it again; a whole
  block would be hours). A file found damaged is remembered for the tab's
  session by its identity as it is then (`ovKey`: address, total, tag -
  12.4): a Resume of its area stops at once with the same sentence; a
  changed file is another identity; after a reload one more try, bounded
  the same way. **The good tiles already fetched are posted before the
  stop** (`ovDamaged`: no new range starts and nothing more goes into a
  batch meanwhile, the batch filling is posted, then "stopped"): before
  round 3 the batch was dropped - the reviewer's all-bombs-at-zoom-14
  file stopped with 287 good tiles of zooms 0 - 13 fetched and "0 of
  1,016 saved"; s19 now finds them in the receiver. Gzip (precompression 1) through
  `DecompressionStream`, counted per chunk.
- **A tile is checked** to be a vector tile at its top level (only field 3
  - layers - length-delimited, exactly filling it) and gzip'd
  (`CompressionStream`); over `max_tile_bytes` gzip'd: set aside "too
  large".
- **Order**: the levels zmin .. z; per level the blocks by row, then
  column; per block: `GET maptiles_missing` (bits) -> `plan` -> the
  ranges, at most 2 at a time (`OV_INFLIGHT`). A block the file lacks, a
  tile outside its block's column / row range, or length 0: a no-tile
  mark. Each blob once however many tiles name it (keyed by offset and
  length); sorted by offset; joined while the gap is under 256 kB and the
  request stays within 8 MiB. Tiles set aside in this run are taken out
  of the bits. Two index entries that share bytes without being the same
  blob (the writer stores each blob once) stop the run "damaged (its tile
  index has entries that overlap)": a way to make one range unpack to far
  more than it holds (the reviewer's file: 1.6 MB of range -> 308 MB).
- **Batches** (`POST maptiles_batch`): up to 4,096 records or 4 MiB (below
  `max_batch_bytes`: the page copies each body once - shorter tasks) or 5 s
  old; one in flight, one filling - also across Pause / Resume: a run
  resumed while its post from before the Pause is still out waits for it
  ("Waiting for the receiver…"), a post clears only its own mark, and
  "Saved" never shows with one out (k5: 2 at once before). A post that
  hangs ends after 60 s + its size at 16 kB/s. The receiver's 503 (busy:
  at most 3 bodies) is a wait (`Retry-After`, 1 s), not a failure; 409
  pauses ("another page is saving"), 507 stops, 401 asks for the token,
  404 says the area is gone, 400 / 403 / 413 / 415 stop with the
  receiver's sentence; anything else 4 tries, then pauses.
- **Memory**, a bound by construction: a source request at most 8 MiB
  (`OV_CUT`), 2 at a time; in the worker per range its bytes, one tile
  unpacked (at most 16 MiB; the decoder may allocate 2 × that + 32 MiB
  while it runs) and the gzip'd tiles not yet handed over - at most
  `OV_PIECE` (4 MiB; a piece goes before a tile would take it past that,
  and one tile is at most `max_tile_bytes`, 2 MiB): a `tiles` job hands
  its tiles over in pieces and waits for the page to take each
  ("more"), and the page takes a piece only as fast as its batches are
  posted (the back-pressure); all of one range may unpack to at most
  64 MiB + 16 × its length (more: "damaged"); 96 MB of tile indexes. On the
  page: the batch filling (4 MiB) + the post's body (4 MiB) + at most 2
  pieces in hand. So at most 4 MiB of tiles per message (s10 piece: the
  control file's largest 3.15 MB, 6.29 MB before and with the mutant
  that hands a range over in one message; the reviewer's overlapping
  file stopped before any tile; 308 MB in one message before).
  Measured: the page's JS heap +5 MB during an 8,591-tile run (DevTools
  `Runtime.getHeapUsage` every 0.25 s).
- **The page stays live**: the run's main-thread work is fetches, the
  bits, the batch's bytes; loops over records yield every 256 records
  (marks every 1,024). Measured (s6, 8,591 tiles of ~8 kB Brotli, 45 MB,
  into the TEST receiver, machine load 30 - 45 on 16 cores): 200 - 500
  tiles/s; the download's own work on the page's thread 0.2 - 0.5 s in
  all (1.0 - 1.3 % of the run), its longest stretch 12 - 41 ms; no long
  task (> 50 ms) in the page. Not with DevTools' Network domain on: it
  copies every batch body on the page's thread (3.4 s of `ovPost`, tasks
  of 1.5 s, the run 3x slower) - the first measurements were that. A
  naive batch builder (16 MiB bodies, no yields, a byte loop) gives
  stretches of 73 - 123 ms: the mutant s6 must catch.
- **A place's outline on the page's thread**: nothing proportional to its
  points but copying the rings to the worker. The geocoder's answer is
  parsed there (`geo`); the parts (`parts`), the cells (`cells`) and the
  outline drawn (`outline`) too. The outline is drawn from levels of
  detail. The rings are walked as `offCellsLib` walks them (12.2: each
  next longitude the one nearest the previous, except an edge with both
  ends exactly on ±180), the closing edge too: it goes to the copy of the
  first point nearest the last one (before round 2 it went back across
  the map - a ring around a pole got a line across the world, the
  whole-world box a line). For every ring a pick keeps this copy is the
  first point itself - exactly `offCellsLib`'s closing edge: a ring whose
  closing copy is 360° away from its first point runs around a pole, the
  `outline` op counts it (`pole`) and the pick is refused (12.1) - so the
  outline drawn and the cells never disagree (round 3: the reviewer's
  rings around a pole had a closing edge drawn the short way with no
  cells under it, `offCellsLib` closing straight back; s17). Level z (z = 0, 2, 4 ... 18, t = 1 / 2^(z+8) of
  the world: a pixel at zoom z) is each ring thinned by distance (t / 2 on
  each axis) and then by Douglas-Peucker within t (a point stays only if
  the line without it would be more than t off) - a smooth wiggle keeps
  few points, where distance thinning alone kept about one a pixel along
  it (8,800 segments a frame for the reviewer's 40-lobed star, 60 - 110 ms
  a draw). **The bound**: every point of the ring lies within (1 +
  1/√2) t of the level's line (t from Douglas-Peucker, t/√2 from the
  thinning), and every point of the line within the same of the ring (a
  kept edge joins two points of the ring, and the ring between them stays
  within that band) - under 1.71 px at the zooms the level is drawn for
  (z - 2 .. z, `ovLod`). Douglas-Peucker's work is capped (3 × 10^7 point
  visits a level; past it the distance thinning alone, within t/√2), so a
  crafted ring cannot tie the worker up. The levels end once one keeps
  half the points, or they hold 3 × the outline's together (at most ~4 ×
  the full outline in memory), or at z 18; a level that keeps 90 % is not
  made. **The last level (z 99) is always the whole ring**, every point
  and edge, drawn past the levels' zooms (before round 2, a level that
  kept 90 % was labelled the last and dropped points: 4 of 300 random
  town-sized outlines had a real point 210 - 3,709 px off the line drawn
  at zoom 16 - s12 below). A frame draws the first level with z >= the
  map's zoom, consecutive segments stroked as one polyline
  (`ovStrokeSegs`: a path of thousands of 2-point pieces strokes several
  times slower). The cells are still worked out from the whole outline
  accepted (at most 5,000 rings, 200,000 points).
  Measured (b2_geo_draw: a 40-lobed star of 5,000 / 20,000 / 60,000 /
  199,000 points; long tasks > 50 ms at the pick, 3 s idle and a 3 s drag
  of the map; load 19 - 26): none at any size (before: 57 ms / 544 /
  648 / 679 ms blocked at the pick and 1.1 - 1.4 s of 2 s dragging from
  20,000 points up; before round 1: 1.2 s and 4.6 s blocked at the pick
  for 60,000 and 199,000 points). One run at load 39 had one 57 - 68 ms
  task at the first pick (5,000 points), not seen again at load ~20 nor
  under the profiler. b_geo_hostile: rings2000 / rings5000 no long task
  (370 ms / 106 ms tasks before), a map frame with the outline 0.4 ms.
- **Opening a file**: the block index read in the worker (`bi`); the
  reviewer's largest accepted index (262,144 entries) gave a 355 ms task
  on the page before; now no long task while the file is opened
  (c_bigbi).

### 12.4 The source (`ovGet`, `ovCatalog`, `ovOpen`)

- Every request: `offGateUrl` on the parsed address and the mixed-content
  check, `mode: 'cors'`, `credentials: 'omit'`, `redirect: 'manual'`,
  `cache: 'no-store'`, only a `Range` header (no `If-Match`: a
  CORS-safelisted request, no preflight - s2 / s3 / s7 / s10 count zero
  OPTIONS in the stand-in's log; with `If-Match` the real host saw 33
  OPTIONS for 34 ranges); a stall timer (30 s without a byte) and a total
  limit: 30 s + the size asked at 16 kB/s (`ovT.rate`) - a glob failure
  (the wait, 5 in a row pause) whose sentence says what came: no answer
  at all, "no answer from the map source in 30 s"; an answer and then
  nothing for at least half the stall time, "the map source stopped
  answering for N s" (said "sends too slowly" before round 2: for a small
  range the total limit is about the stall time, and which timer was
  nearer chose the words); bytes that kept coming, "the map source is too
  slow, under 16 kB/s" - a source that drips a byte now and then (round
  4's words; before: "did not answer within 30 s", "stopped answering
  (nothing for N s)", "sends too slowly (less than 16 kB/s)"). The body
  read with a reader, never more than asked for (a range: exactly its
  length, else "a download from the map source was cut short").
- **A file's identity** (`ovTag`, `ovSame`, `F.id`, `ovKey`) is its total
  (the `Content-Range` total) and its ETag when the page can read one (the
  host sends it and exposes it to CORS). The rules (rounds 2 and 3):
  (a) the weak and strong forms of a tag are the same tag (`W/"x"` =
  `"x"`; a host or a cache in between may weaken a tag of the same bytes);
  (b) a 206 without a readable tag: the total alone decides for that
  answer - the same total is the same file. Chosen over "changed" because
  a host that tags only some answers would otherwise pause the run at
  every Resume and never finish; (c) **a file opened without a readable
  tag takes the first tag an answer brings** (`F.tag`, round 3) and is
  compared by it from then on: two different tags are a change, as for a
  file opened with one (before round 3 it was checked by its total alone
  for good - the reviewer's w6: header untagged, ranges "p-1", the file
  replaced by one of the same length with ranges "q-1": the run "done",
  69 of 139 tiles under wrong coordinates; s18 now: paused "changed", 0
  wrong). Taking a tag is not a change: `F.id` (the keys of what is kept)
  stays as the file was opened - everything kept was read under this F's
  checks; `ovKey(F)` (address, total, tag now) keys the bad-file memory;
  (d) no readable tag at all: the total is the only check.
  **What is and is not caught** (measured with the files P / Q / Q2 of
  the reviewer's `mkperm.py`, every tile naming its file and coordinate,
  the receiver's store judged tile by tile; s13, s18, o3_wrong, o5_w7c):
  caught, no wrong tile stored - another total (with or without tags,
  the tag not exposed), two different readable tags of the same total
  (strong or weak), a file opened untagged whose answers then carry two
  different tags. NOT caught: a replaced file of the same total that
  never brings a readable tag (d: its tiles are read with the old file's
  tile indexes - every one of them wrong, the run "done"); and under (b),
  a host that tags only some answers: the untagged answers of a replaced
  file (same total) are stored before a later tagged answer pauses the
  run - the reviewer's o5_w7c (twelve untagged answers of the replaced
  file, then a tagged one): 27 - 35 tiles under wrong coordinates, still
  there after Resume completed. A host that tags every second answer is
  caught (o3_wrong w7: 69 wrong before round 3, 0 now - the tag taken
  from the first tagged answer meets the replaced file's). The "changed" pause does not take
  anything back: what was stored before it stays (the receiver has no
  record of which answer a tile came from, and deleting the area's tiles
  saved since the last tagged answer would need that record). These are
  blind spots of hosts that tag only some answers or none;
  download.versatiles.org tags and exposes every answer.
- **Everything kept of a file is keyed by its identity**: the page's open
  files (`ovFiles`, reused only by `ovSame`), the sizes, the worker's tile
  indexes (`F.id` + block, never the address and tag alone). Before round
  2 the tile indexes were keyed by address + ETag: a file replaced by one
  of another total but the same (or no readable) tag was opened again on
  Resume and planned with the OLD file's offsets - "16 tiles in a row
  could not be unpacked", or, where the old offsets hold valid tiles of
  other places in the new file, those stored under the wrong coordinates
  with no message (s13 s9 - s11 make that file).
- **Every 206 is checked** against the file as opened (`ovSame`); else its
  body is cancelled unread, and the run pauses with the "changed"
  sentence of 12.1. At that moment `ovFiles` is emptied and the worker
  drops the file's tile indexes (`forget`; with the identity in the keys
  this frees memory - a stale index could not be found anyway). Resume
  opens the file again. A 412 means the same. In a pick the sentence is
  "... pick again". s7's etag rule wraps `ovGet` and finds no answer with
  another ETag handed on; its mutant (no check) is caught.
- Its other failures: a redirect, a Range answered 200 (refused before
  its body is read: the whole planet is 66 GB), no readable
  Content-Range, the gate -> stop with
  the sentence; 429 / 503 / no answer / a network failure (also CORS) ->
  every request waits (Retry-After when the host exposes it, else 2 s
  doubling to 60 s), 5 in a row pause; after a failure ONE request goes
  out at a time (a probe) until one succeeds; other 5xx / 408 / a body cut
  short -> that request again (2 s doubling), the 3rd strike sets its
  tiles aside; another 4xx -> set aside at once. A paused run never
  starts again by itself.
- **Retry-After is not readable** from download.versatiles.org: it is not
  a CORS-safelisted response header and the host's
  `access-control-expose-headers` does not list it (content-length,
  content-range, content-type, etag, accept-ranges). The page obeys it
  when a host exposes it (tested with an exposing stub); for the default
  source the doubling applies.
- **The catalog** (`ovCatalog`, 10 minutes, 2 MiB at most): the
  `osm-vector` dataset's `versions` (at most 50, each a `.versatiles`
  name `[A-Za-z0-9][A-Za-z0-9._-]{0,99}`, each passing the address
  rules); the file = the version with `latest.date` (the undated
  `latest.url` is never used); the size index = `latest.index` when that
  version is the latest. A `.versatiles` setting is the file itself.
- **The file** (`ovOpen`): the 66-byte header (magic, MVT, precompression
  0 / 1 / 2 - Zstandard and others: "The map source's file uses
  Zstandard, which the map can't read - pick another in Setup Settings →
  Map"; a file shorter than its 66 bytes: damaged), offsets and lengths within the file's length (from
  Content-Range), the metadata (its tile schema checked: 12.8; read
  before the block index since round 5), the block index (in the worker: Brotli, a multiple of 33
  bytes, each entry inside the file and its level, no block twice), the
  metadata's `vector_layers` (at most 65,536 UTF-8 bytes as
  `{"vector_layers": ...}` - bytes, as the receiver counts: the set's
  `json`; s10 meta). Kept for the session by URL; a run asks the header
  again and reuses the file only if its identity is the same (an
  untagged header answer is compared by its total: (b)).
- **Errors have their sentence**: an exception that is not one of
  `ovGet`'s (a script error on a file's bytes) becomes "damaged" in
  `ovSrc`; `ovFailed` never reads a missing text. A catalog entry whose
  file name has a broken %-escape is skipped (the others still read).
- **A resume** uses the area's own file (`src`) while the catalog lists
  it; else it stops "The map source no longer has this area's map -
  Download again uses its map of <date>" with Download again.
- **The catalog** is read again at the start of every run (cached 10
  minutes for the pick only): a run notices a newer map.
- **Requests seen by the source**: GETs only. Before round 1 each range
  carried If-Match, a non-simple CORS request: the real run of s9 (below)
  sent 33 preflights for 34 ranges (main measured 33 for 34 in a plain
  session too). Since then a range is a simple request; the replaced
  file is caught by the 206 check above. (s9 was not run again in round
  1: no outside request in that round.)

### 12.5 Sizes before the download

- Nothing of the source is read before a place is picked. Then: the
  catalog, the header, the block index, the metadata (once a session),
  then the tile indexes of the blocks each detail needs, in the order of
  the details, while all of them stay within 16 MiB and 48 requests: those
  details are exact (the tiles present and their bytes), the rest are
  estimated from the source's size index (`latest.index`, fetched once
  a session: the mean bytes a tile per quadtree leaf, summed over the
  area's rectangles). The indexes read are the ones the download needs
  anyway (the worker keeps them).
- Liechtenstein's 141 tiles at zoom 14: exact; Germany: the shallow
  details exact, the deep ones estimated (the planet's zoom-14 tile
  indexes are ~1 MB each).
- The default detail (12.1) is worked out again at each redraw from the
  sizes known then; the user's choice (`ovZ`) is kept apart from it
  (before round 1 the first redraw, with no size known, fixed it: zoom 14
  of 1.3 TB preselected with 476 GB free - e_default_detail).

### 12.6 Tests (scratch `PD/t/`, not committed; `run_all.sh`, `suites.list`)

The TEST receiver `ovd_rx27800` (ports 27800 - 27806, built by
`PD/mkbuild.sh` from this branch with the routes merged), fake heimdall
27803 / 27804, the fixture's stand-in `vthost.py` on 27810 (others on
27830 - 27849), headless Chromium; the geocoder and anything outside
answered through DevTools Fetch. The model of 9.3 - 9.5 (`vmodel.py`)
for suites that script the receiver's refusals.

- s1 reader (16): files from vt_ref's writer - Brotli shared + shuffled,
  gzip, none, loose blocks: every tile = the truth, the rest marks; a
  non-tile and a 40 MB bomb set aside with their sentences; Zstandard, a
  raster file, a block index entry outside the file, a duplicate block:
  the pick says so.
- s2 end to end (21 on the TEST receiver, 20 on the model): Vaduz from the
  fixture; the exact size = vt_ref's blob lengths; OFFMAP_ADD with cells,
  src, date, the set's json; the receiver's file (format pbf, json row,
  attribution) holds exactly the truth + marks; 206 / bytes / at most 2
  at once; no If-Match and no OPTIONS in the stand-in's log (round 1); a
  reload mid-run resumes.
- s3 failures (25): 429, 503 × 5 (waits 2, 4, 8, 16 s, paused, nothing
  asked while paused, Resume), stall, cut, 200 to a Range, no CORS, the
  file replaced (412; round 1: another ETag in a 206 -> paused "changed",
  Resume offered, no OPTIONS), another length, a redirect, the receiver's
  503 / 507 / 409, the area's file gone from the catalog -> Download
  again.
- s4 cells (21): main's numbers for the three saved outlines, 400
  randomized outlines (across the antimeridian, near the poles, several
  rings) + 6 special ones checked by main's `outline_ref.check`, 12
  mutants each caught.
- s5 search (31): Enter / button only, the request's parameters and
  nothing personal, the session cache, ONE pace with the map search
  (1.13 s apart), parts, a point's box, markup escaped, junk and huge
  answers, refusals, the address setting for both searches, the settings
  dialog's checks.
- s6 live (8): an 8,591-tile synthetic planet file (45 MB) into the TEST
  receiver: the numbers in 12.3; at most 2 requests at once by the
  stand-in's own log; every tile held; + the naive-builder mutant.
- s7 engine (6 rules + 11 mutants, 17): the byte ranges equal an
  independent planner's on randomized files (some tiles missing; one
  file the whole square: runs cut at 8 MiB), at most 2 at once, no
  If-Match and no OPTIONS, marks; Retry-After (exposed by a stub); a 200;
  no restart when paused; 412; the 206 check (`ovGet` wrapped: no answer
  with another ETag handed on); the 1 GB bomb. Mutants: no joins, 1 MB
  joins, 16 MB requests, 3 at once, If-Match sent again, no marks,
  Retry-After ignored, a 200 read, a paused run restarting, 412 as a part
  failure, the 206 check skipped, no output limit.
- s8 screenshots (`PD/shots/s8_*`) + an older receiver: no Download
  part; `counting`.
- s10 round 1 (6 rules + 7 mutants, 13; each rule fails on the page
  before round 1 - `s10_round1_oldpage.log`): drip (a source sending a
  byte now and then ends "too slowly"), meta (30,000 × '€' in the
  metadata: not sent, counted in bytes), replresume (the replaced file:
  paused with the sentence, Resume completes the area from the new
  file), rowbomb (16 refused in a row stop the run), piece (no worker
  message over 4 MiB; the overlapping index stops "damaged"),
  reloadpaused (the TEST receiver: Resume at once after the tab's own
  reload - 0.4 s; 11.9 s before). Mutants: no total time limit,
  characters counted, the replaced file kept, no row limit, one message a
  range, overlaps not refused, the tab's marks not kept.
- s11 vecshow (8): the TEST receiver and the renderer's "OpenStreetMap
  (vector)" layer: a running download's tiles drawn by MapLibre without a
  reload (features at map zoom 9: 0 -> 135 while the run is at 10 of 45;
  `PD/shots/s11_vecshow_*`). Swiftshader WebGL in headless Chromium; at a
  load of 45 - 50 the vendor import took long enough that the page's
  place search had to stop waiting for it (12.3, the worker).
- The reviewer's scripts (`PD/v4/t`, copied, re-pointed to 27800 - 27849;
  `round1_v4.sh`), each failing on the page before round 1 and passing
  after: j_nz (B1), e_default_detail (B2), g_ui (B3, B12), d_bombs (B4),
  f2_memory (B5), b_geo_hostile + b2_geo_draw (B6), k_misc k4 (B7),
  c_bigbi (B8), k2 (B9), k3 (B10), h_geo (B11), k5 (B13); with 8 mutants
  that undo a fix, each caught (b1 min / max x, b2 free space ignored,
  b3 name not kept, b12 no focus, b4 no restart, b6 no levels of detail,
  b7 no retry, b13 the round-0 posts). Harness fixes on the way: the
  mutant page needs the Private Network Access flags (as `PD/t/cdp.py`);
  `find` waits for its own search (after Clear the last list is shown);
  d_bombs cancels while a tiles job of bombs is in the worker (the run
  stops itself otherwise) and times from Cancel.
- Round 2 (each stage fails on the page of round 1, 0e5d57d1, and passes
  after; each fix has a mutant that undoes it, caught; logs `PD/v4/out_r2*`,
  `PD/out/s12_*`):
  - s12_outline (node, the page's own worker text; 613 outlines: the
    reviewer's canned and polar ones, its 300 random town-sized polygons,
    200 wiggly stars and thin shapes of 200 - 6,000 points, 100 rings
    across 180; 3,235 levels): the last level is the whole ring, every
    point and edge; every ring point within 1.71 px of each level's line at
    its deepest zoom (worst 1.53 px) and every point of the line within
    1.71 px of the ring (worst 1.24 px); the whole ring has no edge across
    the map but one given on ±180. Mutants: the 90 % level as the last,
    the old closing edge, Douglas-Peucker within 2 t.
  - s13_etag (the reviewer's o_etag with rules for every case): a changed
    file with another ETag, the same ETag, no ETag, an ETag not exposed
    (s1 - s4: paused, Resume without a reload completes from the new file;
    s2 - s4 stopped "16 tiles in a row" before); weak = strong (s6); a tag
    that disappears or comes on the header only (s7, s7b: no pause); the
    header without a tag (s8: the pick offered - refused before); **s9 -
    s11, the serious variant**: `PD/v4/t/mkperm.py` makes P1 and P2 with
    the same tile bytes at the same offsets but P2's tile indexes naming
    other places' tiles (and 4 kB more: another total) - with the same
    ETag, no ETag, an unexposed one the round-1 page completed the area
    with 29 tiles of P1's bytes under places where P2 has others, no
    message; now every tile stored after the change is P2's own. The
    reviewer's o2_etag_stale passes (its last step needed a harness fix:
    the first Resume completes). Mutants: keys by address + ETag without
    `forget`, weak not stripped, rule (b) as "changed", rule (c) refused.
  - s14_alt (the reviewer's 15 bombs + 1 good tile over a z14 block):
    stopped "damaged: 32 of its tiles could not be unpacked" in 39 s (load
    91), a Resume in the tab stops at once with the same sentence, after a
    reload one more try stopped the same way (42 s); before: 675 bombs in
    298 s, then paused "Resume tries them again". Mutants: no cap, no
    memory of the damaged file.
  - s15_wording (`ovT.stall` 4 s): headers then nothing -> "stopped
    answering (nothing for 4 s)" (round 1: "did not answer within 4 s" in
    this stage; "sends too slowly" for the reviewer's); no answer -> "did not
    answer within 4 s"; 8 kB/s -> "sends too slowly". Mutant: the old words.
  - s_misc2 m2 (focus: the place box keeps it when the receiver answers,
    Enter there does not pause the run; mutant: no guard) and m1 (the
    reviewer's Droptown / Dropcity at zoom 16: every point on the line).
  - s16_counting, against the REAL receiver (its counting now real, merge
    e553b3a6), built with the counting slowed (`PD/bin/cslow`: one column
    / one key a step, 200 ms after each - a TEST build only) so that
    Vaduz's area lasts 9 - 17 s to count: the TEST receiver killed with
    SIGKILL (its own pid file) at 10 of 45 saved, started again. A - a new
    tab: "counting tiles…" / "counting…", no Resume, then "10 of 45" and
    the set's 10 tiles exactly as a SQL count of the file, Resume offered,
    completes. B - the saving tab reloaded: its run goes on while the
    receiver counts and ends before the count does; no Resume meanwhile
    (it was offered before this round's fix), 45 of 45 as the file.
    Mutants: `counting` ignored; the ended run exempting its area.
- Fix round 3 (each stage fails on bde7d7fd's page and passes on this
  one; each with a mutant that it catches - scratch `PD/mut3`):
  - item 1, the decoder: the reviewer's v_bad b2 (a fresh page, a search
    while the receiver is away, the receiver back: the pick works again
    without a reload) and b3 (Pause with a job in the worker, a search
    while the receiver is away, Resume: the area completes - before: "the
    tile index of zoom 14 can't be read" at every Resume); s20_nodec (the
    decoder's address refused by the test in the browser during a run:
    paused with the decoder sentence, nothing set aside or remembered as
    bad; the decoder back, the first Resume completes). Mutants: no new
    worker (b2, b3), "no decoder" read as damaged (s20).
  - item 2, a tag taken: s18_adopt (the reviewer's files P / Q, the store
    judged tile by tile): w6 / w6b (opened untagged, the tag taken from
    the ranges - also when the first ranges come untagged) paused
    "changed", no tile under a wrong coordinate (before: done, 69 wrong);
    controls w6c / w6m (untagged header, ranges "p-1" or "p-1" / W/"p-1"
    / none in turn, nothing changes): done without a pause. Mutants: no
    tag taken; taking a tag counted as a change (w6c pauses).
  - item 3, rings around a pole: s17_pole (node, the page's worker: 16
    rings - the reviewer's, closed and unclosed, westward, with an island;
    controls across 180, Antarctica from -180 and from mid-coast, past
    180, the world box, a ring closed on the seam - flagged exactly when
    around a pole, and otherwise every edge drawn on its cells) and
    s17_pole_page (the pick refused with the sentence, nothing drawn, no
    Download; the two-part place says "untick it" and works unticked;
    Antarctica works). Mutant: the flag never set.
  - item 4, the count: q_alt5 (the reviewer's: the post's answer handed
    over 1.5 s late; the stopped and the paused vector run show the
    receiver's count - before 574 / 287 and 84 / 47) and the raster
    run's rh `s10_count` (the same with every tile post; while saving the
    count never above the store counted by SQL; paused equal - before 34
    / 32; a control at 0 ms). Mutant: every state figure taken as clean.
  - the damaged stop: s19_dmgbatch (the all-bombs-at-zoom-14 file: the
    287 good tiles of zooms 0 - 13 in the receiver - before 0; the
    15-bombs file 289 - before 287). Mutant: no post before the stop.
- The raster suites of section 8 (copied and re-pointed to this page and
  the TEST receiver): all pass but t0's "older receiver" check, which
  needs main's receiver without offline maps (not built here). s5_e2e's
  pixel probe and s4_panel's estimate check needed harness fixes (the
  panel is ~55 px taller; the model's state push is up to 1 s late).
  s4's estimate check ("the set's bytes / tiles once it has tiles",
  `offTileBytes`) is a harness timing matter, not the `counting` branch:
  it failed the same at d5926370, before that branch existed; the model
  (`offmodel.py`) never sends `counting`; and the page asks for no state
  at a run's end while the model pushes it at most once a second, so a
  read right after "Saved" can see the old counts (section 11's note on
  it). Round 1 (shared code changed: `offEnd`, `offMine`, `offShow`,
  `offWhoInit`, `srchOnline`): all pass (s1 15, s2 83, s3 33, s4 97, s8
  56, g_gate 9, s6 43 / 45 with a token, s5 28 / 28, s7 4, s9 twins 14)
  but t0's check above.
- s9 the one real run (2026-12-16, download.versatiles.org, the file of
  2026-10-27, 66.6 GB): This view of a village (map zoom 16), detail 14:
  18 tiles (exact: 1.03 MB), the pick read 2.44 MB (catalog, header,
  block index, metadata, the tile indexes), the whole session 3.83 MB in
  36 GETs (34 ranges, all 206 with If-Match after the first; the catalog
  twice) + 33 preflights, 64 s from the first request to the last (pick
  and download); the receiver holds 18 gzip'd
  vector tiles; the request log is `PD/out/s9_real.log` (scratch). A dry
  run of the same script against the stand-in came first.

### 12.7 The page's words (round 4, 2026-12-18)

Every text of Download a map was cut down (the user: "way too wordy ...
short and succinct"): a tooltip is one sentence saying what the control
does; a `?` tip two or three sentences; a note a few words, the number
first; a refusal or failure what happened and what to do. No mechanism,
history or "(...)" asides on the page: they live here. The whole list,
before and after, was handed to the coordinator (scratch
`PD/out/texts.tsv`). What the page no longer says, and where it is now:

- **The source** (the old `?` tips): the VersaTiles file of
  download.versatiles.org, free, run by one person, a new file every few
  months, downloads only ever started by the user, another address the
  user's own choice under its own terms (9.8); an area keeps the date of
  its file (12.1). A catalog `.json` or one `.versatiles` file; a `#` is
  refused because a geocoder's query would go after it (12.1, Settings).
  Nominatim's usage policy - a search only on Enter / Find, at most one a
  second for the whole page (`offGeoSlot`, shared with the map search),
  the address changeable without a new version (9.8). The data's licence
  is ODbL; the page keeps the credit "© OpenStreetMap contributors" (the
  `?` tip, the results' credit line, the map's attribution).
- **How a run works** ("this browser reads the parts it needs ... and
  hands the tiles to the receiver"): 12.3. The page says only "Keep this
  page open until it is done".
- **Why a request failed**: CORS (a host that does not let a page read
  its files looks like no internet: "no internet, or <host> blocks this
  page"), a redirect (never followed: the address to enter is the final
  one), a Range answered with the whole file, no readable
  `Content-Range`, the stall and rate limits (12.4).
- **Why a file is damaged**: the worker's reasons (the header, "not a
  VersaTiles v02 file", the block index, a tile index of zoom z, "its
  tile index has entries that overlap", "16 tiles in a row could not be
  unpacked", "32 of its tiles are not vector tiles", "a part of it unpacks
  to more than N MB", a script error on the file's bytes) are still
  worked out but no longer shown: every one is "The map source sent
  damaged data - try again later" (the bad-file memory, 12.3, keys the
  sentence by the file's identity). To see which, run the stages of 12.6
  or break in `ovDamaged` / `ovOpen`.
- **Tiles skipped**: "n tiles the map source didn't send - skipped for
  now"; the per-tile reason (HTTP status, too large, not a vector tile,
  a broken stream) is still kept in `r.aside` and shown only by the
  raster run's `offAsideWhy` at the end of the run.
- **The size note**: "Exact size" is summed from the blocks' tile
  indexes (within `OV_IDX_BUDGET` / `OV_IDX_REQS`), "Estimated size" from
  the source's size index (12.5); "about" shows the stored gzip (× 1.09),
  the free-space check uses × 1.12.
- **The detail** ("14 = everything; less = smaller"; "Download zoom 0 to
  z"): an area holds every zoom from 0 to the detail picked; zoom 14 is
  the file's deepest (12.1).
- **A ring around a pole**: why it is refused (12.1); the page says
  "<name> can't be downloaded by outline - use This view".

**Disabled controls show their reason in words** (T2): Download's
reasons were in its note already (working out / reading, the error, too
many tiles, no room) except two that were only in its tooltip - another
download running ("Another download is running - wait or Cancel it")
and the receiver not yet answering the Download ("Waiting for the
receiver…"): both now in the note. Find is disabled while a search runs
("Searching…" beside it). An unfinished vector area in the Saved list
shows "another area is saving" where its Resume would be while another
area downloads, the raster row's words (before: "not complete" with the
reason only in a tooltip). This view, the place box, the results, Clear, the parts'
ticks, the detail, the name and Download again are never disabled; no
part ticked is said under them ("Tick at least one part").

### 12.8 The tile schema (round 5, 2026-12-19)

Saved vector maps are drawn with the vendored VersaTiles style (9.1.3,
Shortbread 1.x layer names). VersaTiles may change its tiles in breaking
ways without notice, so a map file whose tiles that style can't draw is
refused rather than saved and drawn wrong. `ovOpen` reads the file's
metadata (the Brotli'd JSON block the header points to) before its block
index and checks it with `ovSchemaWhy`:

Refused only on evidence, with the text that fits (fix round,
2026-12-19: the first version refused every other schema, and metadata
that told nothing, with the "newer receiver" text):

- **`tile_schema` names Shortbread with a major other than 1**
  (`shortbread@2.0`, `SHORTBREAD@3`): "This map needs a newer receiver -
  update the receiver" (`OV_SCHEMA`) - a receiver with a newer style can
  draw it.
- **`tile_schema` names another schema** (`openmaptiles@3.15`, any
  other non-empty string, a 5 kB string with HTML in it), **or names none
  and `vector_layers` is a non-empty list without one of** the four
  layers the style can't do without (`OV_NEED`: `ocean`,
  `water_polygons`, `streets`, `place_labels` - sea and lakes, the roads,
  the place names; without them the map is a blank land colour): "This
  map isn't in the Shortbread layout - it can't be used" (`OV_NOT_SB`) -
  no update helps. (The receiver's own check of an MBTiles upload,
  `schema_of` in `offline_maps.cpp`, asks for `streets`, `ocean`,
  `place_labels`.)
- **Everything else is accepted** as before the check existed:
  - Shortbread 1 however written: the name trimmed and compared without
    case, `shortbread@1` with any dotted minor parts or none
    (`shortbread@1`, `shortbread@1.1`, `shortbread@1.1.0`,
    `Shortbread@1.1`, a trailing space);
  - `tile_schema` empty, whitespace, null or not a string = none named
    (the layers decide); `shortbread` with no readable major = the layers
    decide;
  - metadata that tells nothing: `{}`, `vector_layers` not a list (an
    object, a string) or empty, metadata that is a list or a string,
    missing (length 0) or unreadable (Brotli or JSON fails) - the set then
    gets no `json`. A missing decoder is the decoder pause (12.3), not
    this.

A refusal is `{k: 'stop', schema: true, why}` with one of the two texts (the schema string from the
file is never shown). Where it lands:

- **The pick**: the note says it; the details and their tile counts are
  dropped (`p.per = []`), no Download - only the header and the metadata
  were asked of the host (no block index, no tile), nothing posted.
- **A Resume** (D2): the run's `ovOpen` meets the replaced file. Its new
  identity first pauses "The map source changed - Resume downloads the
  rest" (12.1); the next Resume stops with the sentence - the area as it
  was, nothing more asked than headers and the metadata. The run's row
  ("Stopped: <name>") says why; the Saved list's row still offers Resume,
  which stops the same way.
- **Download again** (`ovAgain`) opens the newest file before it deletes
  anything: a refusal is its alert, the area stays.
- A refused file is not kept in `ovFiles`: the next pick reads its
  header and metadata again (a source fixed meanwhile is used).

What the file holds: the stand-in fixtures' metadata is the public
server's `tiles.json` of 2026-10-27 (`tile_schema: "shortbread@1.1"`,
`version: "1.1"`, 27 `vector_layers`, `tile_format`, the planetiler
keys); the real file's metadata block (bytes 66 - 1,326 of
osm-vector.20261027.versatiles, 1,261 Brotli bytes, read in s9's real
run) was not kept - its size matches the same JSON (1,330 bytes Brotli'd
here) but its keys are not verified.

Tests (scratch `PD/v4/t/s21_schema.py`, fixtures by `mkschema.py`): k1
`shortbread@2.0` "newer receiver" (head + metadata only asked, no set),
k2 `shortbread@1.4` and k3 no key with the 27 layers downloaded
(control), k4 no key with OpenMapTiles layer names, k5 a 5 kB string with
HTML (refused, not shown) and k6 `openmaptiles@3.15` "not Shortbread",
k7 metadata `{}` and k8 `" Shortbread@1.1.0 "` accepted and downloaded,
f 27 metadata forms through `ovSchemaWhy` (the review's 18 and nine
more: no exception, each its answer) and the label, d2 the Resume above.
27 / 27; the first version (ca5ce3ff) fails 7 (k4 - k8, f twice), the
page before the check (b30f37d7) fails k1, k4, k5, d2. Mutants
(`PD/mut5`), each caught: any Shortbread major accepted (k1), the layer
rule skipped (k4), a run skips the check (d2), the metadata read after
the block index again (k1: the block index asked), one text for both
refusals (k4, f), the name compared as written (k8), metadata telling
nothing refused (k7).
