# Map (right-hand pane) and decoder map points

Moved verbatim from `kraken_doa_v2/CLAUDE.md` on 2026-10-24 (that file now keeps
only what every kraken_doa session needs, plus an index of these files). Not
loaded automatically. *Italic* topic names refer to the other files in this
folder (index: `README.md` here, or the table in `kraken_doa_v2/CLAUDE.md`);
"above" / "below" meant elsewhere in the old file.

**🗺 Map (right-hand pane) + decoder map points:**
- Plugins report positions with `host.map_point(kp::MapPoint)` / `map_remove`
  (kraken_plugin.hpp; `kp::Info::map = true` makes the decoder tab offer
  "🗺 Plot on map" - also shown once a decoder has points; off until the
  user ticks it). Stored per decoder in its `Report` (above), sent only
  while ticked. Reporting today: adsb (aircraft), aprs (stations / objects /
  items, marker from the APRS symbol, course / speed from `ccc/sss`, killed
  objects removed, ttl 1 h), dmr (GPS info LC -> the talking radio: id =
  radio ID from the slot's voice LC, label = talker alias), dstar (GPS
  slow data: NMEA RMC / GGA with a valid checksum, DPRS with a valid
  CRC-16/X.25 -> the MY callsign / DPRS callsign). The lib decoders use
  `dig::Report::map()` / `station()` (dig_common.hpp)
- `MessageBuilders::build_map_message()`, 1 Hz on TOPIC_CTL (websocket_server
  map_timer, sent even when empty - it carries the station):
  `{"map":{"full":bool,"station":[lat,lon]|null,"pts":[{v,p,i,la,lo,l,k,h,
  a,s,x,age,ttl}],"keys":["vfo|plugin|id",...]}}` - pts = the points
  updated since the previous push (per-VFO map seq, like the digital
  events), keys = every live point of every decoder that is on with
  "Plot on map" on: pages drop markers whose key is missing (removal,
  expiry, Plot on map off, decoder off). `request_map_full()` (GET_MAP from
  a page opening the map, DIGITAL_OPT map) makes the next push carry all
- UI (kraken_doa.html, "🗺 MAP" block; state `mapState` etc. in the globals
  block because `applyOpModeUI` -> `rpApply` can run before that block is
  evaluated): own canvas slippy map, NO map library - the page must work
  without internet (the plots are the page's own too: `../../../docs/dev/kplot.md`). Web Mercator,
  fractional zoom (tiles of the nearest integer zoom scaled) MAP_MIN_Z 2 -
  MAP_MAX_Z 22: past a layer's deepest tiles (`max` 19) those are scaled up
  (z22 ~3 cm/px, 8x); range rings down to 5 m, graticule to 0.00001 deg
  (decimals from the step), drag / wheel
  / pinch / double-click, 🔍 (search - *🔍 Map search* below) +/− 🏠
  (station, was ⌖) 🎯 (the estimated transmitter) ⤢ (fit all), Street (OSM
  tile.openstreetmap.org) / Satellite (Esri World_Imagery + the
  World_Boundaries_and_Places label layer) - or another provider's layers
  (*Tile providers* below), picked in the Layers popover (*Layers popover*
  below), attribution shown. Tiles: cache
  of 400 (LRU), a failed tile retried after 15 s doubling to 5 min, a missing
  tile drawn from a loaded lower-zoom tile; underneath always a lat/lon
  graticule, so with no internet the markers sit on a plain grid + an
  "offline" notice (tile errors in the last minute and no tile loaded for
  30 s). Station = yellow mast + range rings (step to suit the zoom; the
  mast can be selected and dragged - *📡 Station on the map*).
  Markers by `kind` (aircraft rotated by heading, vehicle, ship, station,
  person, point) in the VFO's colour, label + altitude, greyed after 30 s
  without an update; trails (client-side, last 15 min / 400 points);
  click = popup (the plugin's "key: value" info lines + position, distance
  / bearing from the station, age); status line = counts per VFO decoder
- Right-hand pane: `.doa-panel#right-pane` holds the DoA displays and
  `#map-pane`. `mapToggle()` (the rail's button, the pane's ✕; `mapToggle(true)`
  = "show it on the map": the decoder tab's "Show map" and every feature
  that puts something on the map) / `rpShow('doa'|'map'|'both')` (header
  tabs, coherent only) -> `rpApply()`: body classes `map-on` (the pane
  shows), `rp-off` (coherent mode, the pane hidden), `rp-map` (the map is
  what shows - always outside coherent) and `rp-both`.
  **The rail's button is "DoA & Map" and shows / hides the whole pane
  (2026-11-17, the user's wish; it was "Map" and switched only the map,
  MUSIC DoA always showing).** Two stored flags, because the pane is two
  different things: in coherent mode it is MUSIC DoA / Map / Both -
  `mapState.pane` (default true) says whether it shows, `mapState.tab`
  (default 'doa') what, and the tabs are always there while it shows; hidden,
  MUSIC DoA is hidden too and the spectrum takes the room. Outside coherent
  mode the pane is only the map, shown while `mapState.on` (default false:
  no map until asked for), and the button's label drops "DoA & " (a
  `.coh-only` span). `mapState.on` also means "the map is wanted": picking
  the Map / Both tab sets it. `rpOpen()` = the pane shows in this mode;
  `mapIsOn()` = `on` and `rpOpen()` - what "is the map open" checks use
  (`mapState.on` alone is true while a coherent pane is hidden). A state
  stored before `pane` existed is read as pane shown, on the DoA tab if the
  map was off.
  **Width: one for every tab** (2026-11-17, the user's wish - the MUSIC DoA
  tab was a fixed 280 px and the pane jumped when the tab changed):
  `--map-w` (`rpApplyWidth`, `mapState.w`; 42 % of the room until dragged,
  260 px .. the room less 420 px for the spectrum), `#rp-resizer` on its
  left edge whenever the pane shows (drag; double-click = default). The
  DoA plots fill the pane: `#doa-displays` is a grid of equal columns (one
  per VFO while each gets 240 px, else they stack), and a plot is as large
  as its column and the pane's height allow (`.doa-content` is a size
  container, the plot's `max-width` is `100cqh - 118px` = the card's other
  lines; without container units it stays 250 px). Desktop layout only - in
  the phone layout the pane has no height of its own and nothing changed.
  The plots are drawn at the size shown: `PolarPlot.fit()` /
  `ElevationPlot.fit()` (from a ResizeObserver per display) set the bitmap
  to the canvas's size on screen x devicePixelRatio and scale the drawing
  code's fixed 250-unit space with a transform, so a large plot is sharp. The calibration greying applies to `.doa-content` only.
  localStorage `kraken_map` {on, pane, tab, w, layer, z, mx, my, trails} (the
  provider: `kraken_map_prov`, below); first
  open centres on the station (else the world) and fits the first markers
- Tests: scratchpad mock-server test t_map (offline tiles forced by
  pointing the layers at a closed port) and an end-to-end run of the real
  kraken_doa (from a scratch dir - its own doa_settings.json) fed by a fake
  heimdall streaming a synthetic 1090 MHz recording

**Drive mode (2026-11-18, *drive-mode.md*):** this map, full-window
(`#map-pane` fixed over the hidden page), with a bearing readout and big
buttons over it. `rpOpen()` / `rpApply()` read `driveOn` (the map shows in
every mode; `mapState.on / pane / tab` untouched); `mapSave` keeps the
stored view and DF selection while it is on (`driveMapJson`); the pan /
zoom code turns its Follow off / stops its zoom-out; clicks select
nothing and the menu does not open. Its Layers are `mapLayHtml(['base',
'df'], 'drive')`.

**Layers popover (2026-11-18):**
- The user asked to give the map the View popover's pattern: the layer and
  DF buttons (the base map's segment, Trails, Masts, Viewshed, Replay at the
  top left; Lobe, Lines, Heat, Range in the DF card's header) sat on top of
  the map. Now the map's top left holds one button, **Layers**
  (`#map-lay-btn`, the `layers` icon and the word, the View button's look
  `.view-btn`, 26 px tall like the map's buttons), and they are rows of its
  popover (`#map-lay-pop`, `.view-pop.map-lay-pop`, `role="dialog"`, its
  button `aria-haspopup` / `aria-expanded`; lit while open). Groups, in the
  View popover's style (small caps headings, one row each, the control at
  the right): **Base map** - the provider's layers as a radio list (the
  picked one's name in the accent colour; the old segment's tooltip);
  **Show** - Trails, Masts; **Direction finding** (`.coh-only`) - Lobe,
  Lines, Heat (`mapState.rdfLobe / rdfLines / rdfHeat`); **Tools** (a panel
  of their own) - Viewshed, Replay, Range (Range `.coh-only`), a switch each,
  on while its panel is open (`vsToggle`, `lrToggle`, `rgToggle`). Replay is
  the exception since 2026-11-24 (*bearing-history.md*, "The replay in the
  window"): its controls are in the Bearings window, so its switch is "the
  replay's drawings on the map" - on: drawn, and the Bearings window opens on
  the replay's controls (with nothing loaded they offer to open a log; since
  round 3 the window is then in File mode, its lists - since the timeline,
  2026-12-15, there are no modes: the window shows the lists of files to
  open, and a file opens in its timeline); off:
  nothing of it on the map, the replay stays loaded in the window; its title
  says so. Each row's other
  `title` is the text of the button it replaced. A row is a `<label>`: a
  press on the name works the control.
- **What stayed on the map**: the navigation column at the top right
  (search, zoom, home, the estimated transmitter, fit all) - used while
  looking at the map, one press each - and the DF card's live part: its
  toggle (folds the card), the VFO and talker selectors, the body (status,
  SFN profile, talker timeline, Collect, range km, centre, Reset). The card's
  header is one line now (`.map-df-h` no longer wraps; its selectors give
  way in a narrow pane).
- **Code** (🗺 MAP, after `mapUpdateControls`): `mapLayHtml(groups, scope)`
  draws the rows of any subset of the groups ('base', 'show', 'df',
  'tools') - so another place (drive mode) can show some of them; `scope`
  keeps the ids and the radio name of each copy apart. Every copy is kept
  in sync by `mapLaySync()` (inputs `data-ml` = trails / masts / rdfLobe /
  rdfLines / rdfHeat / vs / lr / rg, `data-ml-layer` = a layer key) and
  works through `mapLaySet()` (`mapSet` - so `localStorage['kraken_map']`
  as before - or the tool's own toggle). `mapLayRender()` (from
  `mapUpdateControls`, so also after Setup Settings → Map saves another
  provider) redraws the rows when the provider's layers change. The sync
  runs from `mapUpdateControls`, `rdfRenderPanel` and `rgRender`, which
  every path that changes these states already calls: the assistant's map
  tools, the map's right-click menu (viewshed sites), a talker picked in the
  DF panel (lobes on), a range's heat map (the recording's Replay before the
  timeline) or a dropped log, the panels'
  own closes. `mapLayOn` / `mapLayRO` are in the globals block, the rows'
  table inside `mapLayHtml` (`mapUpdateControls` can run before the
  section is evaluated).
- **Placement and dismissal** are shared with the View popover and "All
  decoders" (VIEW POPOVER: `popPlace`, `popDismiss` - *sidebar.md*): under
  the button with the left edges aligned, inside the window AND the map
  pane's visible part (6 px in, as the map's buttons); with no room below
  (a short map in Both, a phone) it gets shorter and scrolls - never above
  the button (that is outside the map) - and narrower than 220 px only in
  a pane narrower than that. Placed again when the map pane changes size
  (a ResizeObserver: the pane dragged, Both's divider) and on a page resize
  event; closed by the button, Esc (focus back on the button), a press
  outside it and its button, a change of the window's size, a scroll of
  what holds the button (the phone's page) and the map being hidden (the
  button has no box any more). Not modal: a switch acts at once and the
  popover stays open. A press on a `?` help-mode button keeps it open; in
  help mode a tap on a row shows its tip and does nothing (the page's help
  code; press and hold works on the rows, they are not the canvas).
- **Viewshed and Range got a close cross** (`.map-vs-h .x.cl`, right of
  their fold): their buttons were one press away on the map, the switch is
  two; the cross closes the tool in one (`vsToggle` / `rgToggle`), the
  Replay strip already had one (`lrClose`; since 2026-11-24 the replay's
  Close in the Bearings window). The switches follow all three.
- The replay's drawings (since round 3, 2026-11-25, *bearing-history.md*
  "The window's two modes" - the modes are gone since the timeline; the
  timeframes are the window's ranges): with selected timeframes the heat map is made
  from their rows only, and the rows taken standing still give one record
  per place (the stay-point rule, *bearing-history.md* "FINDINGS6 and the
  place rule as safety and yield"): drawn from the place as a fan - the rows'
  mean lobe, every direction they saw - with a labelled line per direction
  they point at ("100.2° ±4.0° scatter (300 rows)"; two: "100.2° (50 %)",
  "129.9° (50 %)") and,
  for a spread, no line but its label ("moved 67° → 147° (600 rows)"), in the
  replay's heat-map layer (`lrDraw`, shown up to the playhead like the
  rest). The map's drawings keep each row's own heading whatever frame
  the Bearings graph shows.
- **Where the map comes from** (2026-12-18): right of the Layers button a
  badge says where the base map in view comes from - "Offline map",
  "Online map", "Online + saved" or "No internet" (`mapSrcBadge`; rules in
  `offline-maps.md` section 6).
- **Saved maps used by themselves** (A1, 2026-12-18): with an online
  street map chosen (Street / Dark), a saved vector OpenStreetMap map
  that holds the whole view is drawn in its place without asking the
  internet; when the chosen source does not answer (any layer), the best
  saved map of the view replaces the grid. The chosen layer stays chosen
  (`mapLayer`); what is drawn is `mapDrawnL`. Switch: Layers → Base map
  → Use saved maps (on by default). Rules, readers, tests:
  `offline-maps.md` section 6.
- **Phone**: the button 32 px tall, the popover `min(320px, 100vw - 16px)`
  wide (inside the map pane), rows 42 px, 20 px radios, the switches at
  their touch size.
- Tests (scratch `test_layers.py`, headless Chromium with real mouse, key
  and touch events, 138 checks): the removed ids nowhere in the source; the
  top left holds only the Layers button (icon, word, aria, the right-hand
  column's height); the DF card's header one line (with the talker
  selector too, in a 260 px pane), its fold, VFO selector, Collect; the
  popover under the button inside the map pane and the window, on top, at
  1700 / 1300 px, with the pane dragged to 260 px, in Both with a short
  map (it scrolls; placed again when the divider moves) and on a 400 px
  phone (as wide as allowed, 42 px rows); the groups, rows, titles, one
  column for the controls; a base map picked (state, storage, the tiles
  redraw), also after Setup Settings saved Stadia Maps (four layers) and
  the custom provider (one); each switch by its control and by its name,
  stored, following a change made elsewhere; Viewshed / Replay / Range open
  and close their panels and follow the panels' own closes and toggles
  from code; every dismissal path, Tab into it, Enter; help mode and press
  and hold; View and Layers closing each other; independent mode without
  Direction finding and Range; no JS errors. `test_page.py` opens the
  viewshed and the replay through the popover now, `test_merge.py` counts
  the base map rows.

**🗺 Online vector map (Order 9, 2026-12-19; the "🌐 ONLINE VECTOR MAP" block,
before "🗺 OFFLINE MAPS"):** the user: vector tiles online too - smaller
and clearer - with "just the VersaTiles server settings". Layers → Base
map gets ONE row, **Vector**, after the provider's own rows, with every
provider (Custom too); Street stays the default. Its colours are
**Vector Style**'s (Order 14, 2026-12-20; the user: "Keep OpenStreetMap
(Vector), but remove Vector Dark, and always show the light/dark Style,
but rename it to Vector Style. Vector Style controls both online Vector,
and offline saved Vector") - Auto / Light / Dark, always in Base map
(after the vector and saved rows, before "Use saved maps"), tip "The
vector maps' colours", stored as `mapState.vecTheme`. Until Order 14 the
page had a second row, Vector dark (`vt:dark`), and the Style row only
with a saved vector map.
- **Key** `vt:light` (`VTO_KEY`): not a provider key, not `saved:`. The
  style in force: `vtoTh()` - Light or Dark picked; Auto = light, dark in
  drive mode's Night. `mapLayerKey()` returns the key while that style
  can be used, else the layer drawn in its place (`vtoFallKey`: with dark
  colours the provider's `dark` if it has one, else `street`);
  `mapLayer()` gives the layer object of the style in force
  `{ovt: 'light'|'dark', name 'Vector', osm, light, max 22}`. A stored
  `vt:dark` (an older page, also one still open in another tab) is read
  at load as `vt:light` and, with Vector Style Auto, Vector Style Dark -
  what was shown stays (`mapState`'s reading). The page of b30f37d7
  reading a stored `vt:*` key: `mapLayerKey()` =
  `mapHas(ls, k) ? k : Object.keys(ls)[0]`, the provider's first layer
  (Street) - tested (`oldkey` below).
- **Vector Style changed** while Vector is drawn: the colours change IN
  PLACE (`vtoApply`): when the two styles have the same tiles, fonts and
  sprite (the address table `tab`; VersaTiles' colorful /
  colorful-dark do) MapLibre gets the other style as a difference
  (`setStyle(..., {diff: true})`, the same `kvto://h/<gen>/` addresses):
  the tiles, the requests running and the picture stay - measured: 1
  request (the other style), 0 grid frames, no one-colour frame; while
  the other style loads the one before stays drawn (`vtoFrame`). A
  server whose two styles differ in tiles, fonts or sprite: the full
  rebuild of before (`diff: false`, a new `gen`, the tiles asked again;
  grid frames possible while it loads). Each style keeps its own state
  (`vto.st.light` / `.dark`: can't be used, failed to draw, loading) -
  one that can't be used does not block the other; the row shows the
  state of the style in force. A change of the style in force (a click;
  under Auto drive mode's Day / Night) is tried as picking the row was
  (`vtoThemeTry` -> `vtoPicked`), and starts the "doesn't answer" verdict
  afresh (below).
- **Server** (Setup Settings → Map → "Vector layers server" - "Vector map
  server" until fix round 9 -, stored as `vt`
  in `kraken_offmap_src` beside "Vector map source" and "Place search",
  same checks; empty = `https://tiles.versatiles.org`; this receiver's own
  origin refused). Styles `/assets/styles/colorful/style.json` and
  `colorful-dark/style.json`, the server's own: style, fonts, sprite and
  tiles always match.
- **Host lock**: every address the style names - its sources' `tiles`,
  `glyphs`, `sprite` (resolved against the style's address) - must be
  http(s) on the server's origin, without user name or fragment, else the
  style is refused (a `blob:` address carries the server's origin inside:
  refused by its scheme); `vtoReq` checks each request again (`vtoOwn`)
  before it goes out. No request of this layer follows a redirect (style,
  tiles, fonts, sprite, the check and the probe: `redirect: 'manual'`);
  a redirect is an answer that can't be used (below). A font name or range
  that could leave the glyphs path (`%`, `/`, `\`, `..`) is refused, and
  the built address must stay under the glyph template's path (`tab.gp`). The style is rewritten to `kvto://h/<gen>/t<i>/{z}/{x}/{y}`,
  `.../g/{fontstack}/{range}`, `.../s<i>/sprite` (`vtoStyleFor`), so every
  request goes through the page's loader (`vtoReq`, MapLibre's
  `addProtocol`); sky and terrain dropped, mercator.
- **Limits** (`vtoVet`): style 2 MiB, JSON, version 8, 1000 layers of
  known types, 8 sources, each `type: vector` with inline `tiles` (a
  TileJSON `url` refused), scheme xyz, one template with {z}{x}{y}; tiles
  the saved map's inflated limit (`VEC_TILE_MAX`); sprite and glyph files
  4 MiB, a sprite picture a PNG (signature and IHDR, else refused) of at
  most 4096 px a side (header read before decoding). Bodies are read in a
  stream and stopped at the limit. Time limits watch for SILENCE, never
  an answer's whole time (fix round 11; round 9 cut whole answers, so a
  slow link never drew): a request is out of time only when no byte came
  for its limit - to its first byte (headers) style 15 s
  (`VTO_TO_STYLE`), tiles 20 s (`VTO_TO_TILE`), fonts and sprite 8 s
  (`VTO_TO_FILE`), then 20 s between bytes (`VTO_TO_GAP`). The silence
  counts from the last byte of a request sent BEFORE it too (`vto.runs`):
  on a busy link a request waits its turn behind the earlier ones; bytes
  for later ones mean it is passed over (counting every request's bytes
  kept a font file that never answers waiting while the tiles came - the
  labels late); 60 s at most without a byte of its own (`VTO_TO_OWN`). At
  most 6 requests run (below), so none waits inside the browser for an
  HTTP/1.1 connection. An answer still arriving is never cut.
- **Requests** (`vtoQ` / `vtoPump` / `vtoRun`): plain GETs, `mode: cors`,
  `credentials: omit`, the default cache mode, no header of the page's
  own; the referrer as for the page's other outside requests (terrain,
  Overpass: the browser's default, the origin only). At most 6 at once
  (8 before fix round 11: on HTTP/1.1 the browser's 6 connections a host
  made two wait inside the browser);
  map requests only while the map is shown (pane on screen, tab visible,
  this layer drawn or being made ready); MapLibre's `prefetchZoomDelta` 0.
  A PAUSE is something the server asks for, and only that (fix round 11):
  a readable 429 or 503 stops all requests until its Retry-After (seconds
  or a date, 1 hour at most - `VTO_HOLD_MAX`; none, 0 or a date already
  gone: 30 s, doubling to 10 min over pauses that follow each other - ONE
  step per pause however many 429 / 503 come in it; reset by a readable
  answer), or `VTO_NF` = 4 DIFFERENT style / tile requests in a row
  failing unreadably (an error answer without CORS: the check below
  answered; not a time-out; an address that failed so before counts once
  in the page - `vto.nfS`, fix round 13) - a pause the page only GUESSES:
  30 s (`VTO_GUESS`), never doubled, never stored (doubling and storing
  belong to pauses the server asked for in words the page could read).
  A failed connection is never a pause and stores nothing. Kept over a reload (`kraken_vto_hold`, per
  server), cut to 1 hour from the moment it is read (a clock set back, a
  far date). After any pause ONE request goes first (`vto.gate`); the
  rest when it is answered without 429 / 503. During a pause what is on
  screen stays. Requests the browser cuts because the page is leaving (a
  reload, a close: after `pagehide`) count for nothing.
  The check (`vtoCheck`, R11-3 (a)): after a request that got no answer
  the page can read (the connection failed, out of time, an error answer
  without CORS) ONE request for the server's style address (no
  credentials, no header of the page's own, no redirect followed), judged
  when its headers arrive (8 s of silence, `VTO_CHECK`; its body not read)
  - or at any byte of the server's for another request since the failure.
  It is a CORS request (`mode: cors`), not `no-cors` as the rule asked:
  Chromium refuses `{mode: 'no-cors', redirect: 'manual'}` at once
  (TypeError in 2 ms against a healthy server; `redirect: 'error'` too),
  and a no-cors request that follows redirects leaves the host lock. The
  style answers with CORS, or the layer could not be drawn at all; a
  server whose answer at the style address lacks CORS counts as not
  answering.
  Failures while one runs (or within 2 s of its end) take its verdict.
  Answered: the failed request is a hole only; no answer: the server
  does not answer (`vto.dead`, below).
  A failed tile is asked again after 2 s, doubling to 60 s
  (`vtoRetryLater`, `refreshTiles`; one timer, only with a finite time; an
  entry asked and not requested by MapLibre within 30 s, or aborted, is
  dropped; one the CURRENT view does not need when it is due - its level
  and place, `vtoInView` - is forgotten, fix round 13). After a pause,
  until a readable answer (`vto.gate`), a queued tile request the current
  view does not need waits in the queue (MapLibre's and the probe's -
  `j.tile`, `vto.vuT`): sent if the view comes back to it, gone when
  MapLibre lets it go - a look outside is not asked again at the pause's
  end (with 404s without CORS there: one guessed pause, not a chain). The style: 4xx (not 408) = can't be used; no answer / 5xx =
  the server does not answer (below).
- **Fonts or sprite failing** (5xx, cut, 8 s): handed to MapLibre as
  failed, so the tiles draw without those labels / icons; asked again in
  the background after 2 s doubling to 60 s while the map is shown
  (`vtoFixLater`), and when one comes the map asks again (`setGlyphs` /
  `setSprite`, the 1 × 1 stand-ins of missing icons removed first, then
  `refreshTiles` for each source: `setGlyphs` alone does not lay the tiles
  out again - from the answers kept in the page: `vtoMemPut` keeps every
  tile, font and sprite answer, 400 / 24 MB at most, the oldest going,
  and `vtoReq` serves them for 15 s after such a refresh, `VTO_MEM_USE`;
  fix round 11: the refresh asked every tile of the view again, and with
  `no-store` answers the browser's cache had none - each late file cost
  the whole view again). While a font range fails MapLibre draws those labels itself
  with a local font ("Rendering codepoint ... locally"), so labels never
  vanish - they come back in the style's font. No pause and no latch for
  these alone.
- **Credit** (`vtoAttr`): the style's sources' `attribution` reduced to
  text and escaped http(s) links (an inert document's DOMParser; parts
  split at · and |, repeats dropped), then "VersaTiles" linked (another
  server: its host). Limited before any HTML is built, never cut after:
  a part's text 120 characters (`VTO_ATTR_TXT`), a link's address 300
  (`VTO_ATTR_URL`; longer: the text without the link), 8 parts, 400
  characters in all; the input 16 KiB per source. Control and bidi
  formatting characters are removed from its text (`VTO_ATTR_CC`, fix
  round 11). The landcover source brings "ESA WorldCover 2021
  (CC BY 4.0)".
- **The server does not answer** (`vtoDownWhy`, ONE definition - the
  same as rule (c) has for raster sources, `offline-maps.md` 9.7 /
  section 6; fix round 11), keyed `vt|<server>|<key>|<style in force>`
  (`mapSrcKey`; the style since Order 15: a Vector Style change starts
  the verdict afresh, as picking the other row did - while the server is
  known not to answer the style in force is asked at once as the user's
  (`vtoUserAsk`), what stands in stays until Vector has drawn or the
  verdict comes again by its own rules; a pause the server asked for is
  kept: still "busy", nothing asked), on
  the layer's own health, not the raster tiles'. An HTTP answer of any
  status is an answer. The server does not answer only when (i) the view
  has NOTHING of it on screen (`vtoViewHas`, fix round 12: a tile of the
  chosen style's main source - the most detail; landcover alone is an
  empty-looking map - loaded in this page - `got`, kept when a later ask of the
  same address fails - that overlaps the view at its tile zoom or at a
  level MapLibre draws in place of missing ones, 10 up / 3 down; after a
  zoom step the level before counts, as MapLibre keeps drawing it; its
  view's own addresses at the new level are all new) and
  no usable answer (style or tile) has come for 30 s since its first
  failure (`vto.badAt`, `VTO_QUIET` - errors, short pauses that repeat)
  or a pause ends more than 15 s from now (`VTO_DOWN_HOLD`; then at
  once); or (ii) a request got no answer and the check got none either
  (`vto.dead`, until any byte or answer of the server's); or (iii) a
  pause ends more than 15 s from now and the view LACKS tiles (holes the
  pause keeps the page from filling) with something on screen - replaced
  after 15 s, as after a lost connection (fix round 13; a view that is
  whole stays Vector through the pause; shorter pauses: holes with the
  "busy" word). From (ii) until a look is answered the page asks the
  server NOTHING but the looks and the user's click (`vtoPump`: `j.look`
  - the probe's request - and `j.user`; failed tiles are not asked again
  at their own pace, tiles a moved or zoomed view needs wait in the
  queue); a look answered: everything the view needs at once
  (`vtoHeard` -> `vtoRetryNow`, `vtoPump`; fix round 13). Everything else
  is a failed TILE: a hole, asked again at its own pace, never the layer
  (one request out of time with the check answered, an unreadable 404 /
  429, scattered failures). In its place: a saved map holding part of the
  view - at once, the quiet switch; else the provider's Street (dark
  colours in force: its Dark where it has one) from its own source under its own
  rules (`mapAuto.fk`) - at once when Vector has nothing of the view
  drawn, with something drawn only after 15 s without an answer
  (`VTO_FALL_WAIT`; until then the map stays with its holes). Vector's
  picture stays on screen while Street's tiles of the view load
  (`mapAuto.fprep`, `mapFallReady`, `MAP_AUTO_PREP` at most): never a
  frame of the grid; the badge keeps naming it meanwhile ("Online map",
  never "No internet" for those frames). The latch's look again (`mapAutoProbe`): 3 s after,
  doubling to 60 s (`VTO_LOOK_MAX`, fix round 13; the style's retry too;
  the raster probe keeps 15 s to 5 min), and at once at the browser's `online` event - ONE
  request, round the view's tiles; an answer ends it when (i) / (ii) no
  longer hold - a pause running out ends nothing (its requests still wait:
  the online map made ready then gave way to the grid), the view moved
  onto tiles Vector has does (no verify of the latch's own:
  `mapAutoVerify` is the raster sources'). The chosen layer stays; the way back is quiet (`mapAuto.vprep`
  also from Street: id `fall`).
- **The row and the badge** say what is true, three states: no answer -
  "no answer", "The server doesn't answer; <layer drawn> is shown.", the
  badge tip "<server> doesn't answer; ..."; the server busy (a pause in
  force, or one asked for after its last usable answer: `vtoBusy`) and
  the layer not drawn - "busy", "The server is busy; <layer drawn> is
  shown." - or Vector drawn while a pause is in force and the view lacks
  tiles (fix round 13): "busy", "The server is busy." / "... until
  14:32." (the holes stay; the row is synced at every frame its state
  changes, `vto.rowSig`) ("The server is busy until 14:32; ..." when the pause ends more
  than a minute from now, the page's own time format; the badge tip
  "<server> is busy; ..." likewise); a redirect - below. In a pause the
  other Vector Style picked shows "busy" at once. A click on a row that
  says busy or no answer asks ONE request now, past a pause
  (`vtoUserAsk`, `j.user`): the style if it is not loaded, else a tile of
  the view not drawn - that address already waiting in the queue
  (MapLibre's, the probe's) goes now as the user's; running already: its
  answer (fix round 13); a good answer ends the pause and the latch, anything else
  continues them at their next step.
- **Can't be used** (not JSON, over a limit, host lock, 4xx, MapLibre
  refuses it - an error before it loads, an exception from it, or not
  loaded 15 s after while nothing was asked - nothing drawn though tiles
  came, no WebGL, the crash guard): `vto.st[th] = {s: 'bad'}`. "Nothing
  drawn" is judged from the tiles, not the view (`vtoJudge`, fix round 9):
  the names of the layers with a feature in each loaded tile are read
  (`vtoMvtNames`); a match with one of the style's `source-layer`s = good;
  `VTO_JUDGE_N` (3) layer names with data and no match = can't be used;
  fewer = no verdict (a sparse tile: one layer of data is not refused); the row
  says "can't be used" (title: "The server's map style can't be used;
  Street is shown."; a redirect of the STYLE address - `vtoRedirected`,
  both styles: "The server's address redirects; Street is shown.", and
  Setup Settings opens with "The Vector layers server redirects - enter
  its final address."; no pause. A redirected tile, font or sprite file
  is a failed file - a hole, fonts / sprite as failed, no re-ask - not
  asked again until the page loads or the row is picked (`vto.rdu`, fix
  round 13); nothing of the view drawn for 30 s: rule (b)[i], and when
  redirects were the failures (`vto.rdLast`) the row says "can't be
  used" with the redirect tip; a click on it asks them again), the provider's Street (dark colours: its Dark) is
  drawn, the chosen layer stays, the badge tip starts "Vector can't be
  used; ". Tried again when the row is picked again (`vtoRepick`, also on
  the checked row) and at the next load.
- **Saved maps** (rule (b)): Vector counts as an online street map; the
  saved vector map drawn in its place, made ready under it or picked as
  its own row has Vector Style's colours (`vecTheme` = `vtoTh`; under
  Auto also dark when drawn in place of the provider's Dark). The way back is
  quiet both ways (`mapAuto.vprep`; `offline-maps.md` section 6) while the
  saved map still holds part of the view; when it holds none (Home, a
  search result, a long drag - also one in many steps) the online map is
  shown at once, as it loads, and the badge says "Online map" from that
  frame (fix round 10: it waited for the online tiles to settle).
- **Two maps**: the online vector map has its own MapLibre map
  (`#map-vto`, the `vto` object) beside the saved one (`#map-vec`): each
  keeps its own style and tile cache, so neither waits for the other's
  style at a switch. The one being made ready lies under the drawn one
  (`vtoOrder`). Cost: a second WebGL context and canvas (the pane's
  device pixels × 4 bytes, ×2 for the drawing buffer: 0.58 M px = 4.6 MB
  on the 1600 × 1000 test window) plus its tiles (MapLibre's cache, GPU
  buffers; not measured - the JS heap, 29 - 37 MB, did not show it). An
  online map not shown for 60 s is removed (its context and tiles freed;
  made again when needed).
- **Save this view**: not offered with a Vector layer - "The Vector
  server doesn't allow saving - use Download a map." in the panel.
- **Crash guard** (`vtoStrike` / `vtoTrip`, `kraken_vto_strikes.<page id>`, the
  saved map's rule: two loads that ended while it was drawing, tripped =
  "failed to draw" and Street). A tripped layer stays out across page
  loads (`kraken_vto_out`, for the server it happened on: `s`, a digest
  of its address, also in the strikes' set id - another server saved is
  asked afresh; fix round 11; a strike of a page before it, `online:<th>`
  without a server, counts with the current server's: tabs of both pages
  open during an update) until its row is picked - then one try; it is
  in again when that try survives (`vtoSurvived`). Only strikes of pages
  that have ended count (fix round 9, R9-14: each page's Web Lock, a
  heartbeat without one - `offline-maps.md` section 11, *The crash
  guard*): tabs waiting for a slow or silent server never trip it. Each
  page's strike under a key of its own (fix round 10: tabs ending in the
  same instant lost each other's removals from one shared record).
- Tests (scratch `PV/r8/t/r9.py`, a local VersaTiles stand-in on real
  HTTP that logs each request's headers - the rig sends
  `tiles.versatiles.org` there - and serves the real style, fonts and
  sprite with the Vaduz Shortbread tiles), on the new page, on b30f37d7
  and on mutants: journey (rows, Vector draws with 234 labels and 126
  icons, only z14 + z10 tiles of the view, Vector dark - now Vector Style Dark), credit (with and
  without landcover; hostile attribution), host lock (tiles, glyphs,
  sprite, the receiver, relative addresses), 429 (6 s, a date, none: 30
  then 60 s), bad styles (not JSON, 2 MiB, version 9, url, nothing drawn,
  MapLibre exception, 404; Stadia → Dark), the server cut (latch 30 s,
  probe 30 s apart, back quietly), entering / leaving Vaduz (one switch,
  no grid frame), Use saved maps, hidden pane / tab / another layer, the
  crash guard, no WebGL, the old page's fallback, the server field, zoom
  22. Numbers: `offline-maps.md` section 11, Order 9. Fix round 9 (scratch
  `PV/r9v/t/r9.py`; the stand-in sends `no-store` and each case has a
  fresh browser profile - the real tiles' `max-age=21600` would answer a
  later case from an earlier one's cache - and checks its requests
  arrived): section 11, "Fix round 9". Fix round 11 (slow links, one
  definition of "doesn't answer", pauses only on request, the user's
  click; scratch `PV/r9v/t11/`): section 11, "Fix round 11". Orders 14 /
  15 (one Vector row, Vector Style; scratch `PV/r9v/t11/r14.py`):
  section 11, "Order 14 / 15".

**🗺 Offline maps (2026-12-16):** parts of the map kept in the receiver -
saved views of the sources that allow it and MBTiles files; the saved tiles
come first in `mapDrawTile`, `saved:<set id>` rows in Layers -> Base map, a
panel in Layers -> Tools. Contract, design and tests: *offline-maps.md*.
Which providers may be saved: their `offline` descriptor and `OFF_NO` there.
Vector maps (OpenStreetMap from the VersaTiles planet file, drawn by
MapLibre GL): the panel's *Download a map* (the view, or a place found by
name - a city, a state, a country - as cells of its outline); its two
addresses (map source, place search) in Setup Settings -> Map; contract
9.8, design and tests section 12 there.

A saved **vector** set (OpenStreetMap, Shortbread schema) is drawn by the
vendored MapLibre GL JS on `#map-vec`, a canvas UNDER `#map-canvas`, in step
with the page's view at every frame (`vecFrame` in `mapDrawNow`; section
"🗺 VECTOR BASE MAP"); the page's gestures, overlays and credit stay its
own. Design, decisions and tests: *offline-maps.md* sections 9.7 and 11.

**Tile providers (⚙ Setup Settings - "⚙ Settings" until 2026-11-17 -, 2026-10-25):**
- The top bar's ⚙ (`#settings-btn`, at the right end, as tall as the chips' and the telemetry's lines;
  on the phone's bar on the status chips' line - *sidebar.md*, "Top bar and
  rail") opens ⚙ Setup Settings (`#set-dlg-bg`, the saved-frequency dialog's
  `.sf-dlg` look; "⚙ SETUP SETTINGS" section of the page; its tabs - *sidebar.md*,
  "Setup Settings dialog"). Its 🗺 Map tab picks
  the provider and takes its API key: OpenStreetMap + Esri (default, no
  key), Mapbox (public token, `styles/v1` raster tiles, 512 px), Google
  Maps (Map Tiles API), Azure Maps, MapTiler, Thunderforest, Stadia Maps
  (key optional: domain auth), HERE (Raster Tile API v3), USGS The National
  Map (Topo, Imagery; no key), Sentinel-2 cloudless 2016 by EOX (no key),
  LINZ Basemaps (Aerial, Topographic; key) - those three added 2026-12-16
  for Offline maps -, Custom (an XYZ
  template: `{z} {x} {y} {-y} {s} {key}`, deepest zoom, dark flag,
  attribution text - escaped). Test loads one tile (on failure a `fetch`
  of it reads the server's error where CORS allows, e.g. Mapbox's "Invalid
  Token"); for Google it creates a session (Google's error says what's
  wrong: key invalid, API not enabled). Save refuses a missing key or a
  non-http(s) URL; Escape / ✕ / a click outside cancels, Enter saves.
- Per browser, deliberately not in the receiver: localStorage
  `kraken_map_prov` {p, keys: {provider: key}, cu: {url, max, attr, dark}}
  - every provider's key is kept, so switching back needs no retyping.
  The key is only in the tile URLs the browser fetches; it never reaches
  kraken_doa, `doa_settings.json` or other browsers. Referrer / origin
  restrictions on a key must allow the page's address (the dialog shows
  `location.origin`). Git backstop: `.githooks/pre-push` blocks a push
  that adds a recognisable map key to any file - not every provider's key
  can be told by its shape (`docs/dev/run-and-deploy.md`, *Git Secret
  Guards*, lists what is caught) - so keep real keys out of tests and docs.
- Code: `MAP_PROVIDERS` (map section) - each provider's `layers` (Street /
  Satellite / Terrain / Dark ...; the keys are shared, so `mapState.layer`
  keeps "satellite" across providers and a provider without it shows its
  first layer: `mapLayerKey()`), `mapProvId()` (falls back to OSM if the
  key is missing), `mapLayer()`, `mapProvCtx()` (the URL-encoded key).
  Layer flags replace the old `'street'` / `'satellite'` tests: `light`
  (rings drawn dark), `bg`, `osm` (credits OSM itself: no extra OSM
  attribution for masts / addresses), `tile: 512` (fetched from the zoom
  below; the lower-zoom fallback crops by `naturalWidth`), `labels`
  (overlay: Esri, Azure). A url function may return null (not ready: no
  tile drawn, `mapDraw()` again when it is).
- Google: `createSession` (POST, mapType roadmap / satellite + layerRoadmap
  = hybrid / terrain + layerRoadmap; language / region from
  `navigator.language`) per map type, stored in localStorage
  `kraken_map_gs` with a hash of the key so a reload reuses it (and the
  browser's HTTP cache of the tiles); renewed 10 min before `expiry`;
  failures back off 15 s doubling to 5 min and show in the offline notice.
  Tiles are `<img>` loads without a readable status, so the viewport
  request is the session's probe: HTTP 400 / 401 / 403 / 404 = Google
  refused the session before its expiry (revoked, wrong clock) ->
  `gmReject()` drops it and the next draw makes a new one - at once the
  first time, then only after 15 s doubling to 5 min (`rej`, reset by an
  accepted viewport request), so a bad key can't loop `createSession`.
  Save in ⚙ Setup Settings discards every stored session (re-saving the same
  key is a real fresh start).
  Attribution: "Google Maps" (the policy accepts the text where the logo
  doesn't fit) + the `copyright` of `tile/v1/viewport` for the view.
  `maxZoomRects` sets the view's zoom limit (`mapDynZ`, read by
  `mapLayerMax()`; `mapZoomFor()`): the rects can nest, so the deepest
  zoom of the rects holding the view's centre, else (none holds it) the
  shallowest of all; applied only if the reply is still for the view
  shown, a change redraws at once (tiles at the new limit), reset when the
  provider / layer changes or Settings are saved.
- Azure: `map/tile` 2024-04-01 (`microsoft.base.road`, `microsoft.imagery`
  + `microsoft.base.hybrid.road` labels, `microsoft.base.darkgrey`,
  `tileSize=256`, `subscription-key` in the query); attribution from
  `map/attribution` for the view (its HTML links reduced to text with
  DOMParser, then escaped); a view across the antimeridian (west > east)
  asks with bounds -180..180. Until (or whenever) that is missing the
  layers show a static "© Microsoft, © TomTom" (`attrFb`: the layer's
  `attr` stands in for the fetched credit and is dropped once it is there).
- `mapAttrDyn()`: providers with `attrq` (Google, Azure) are asked for the
  view's attribution 1 s after the view stops changing (key: provider,
  layer, the view's zoom - not the limited one, so a limit that arrives
  doesn't ask again - bounds to 0.01 deg); the result shows until the next
  one.
  A failed fetch is retried after 15 s doubling to 5 min even if the view
  stays (`mapDynRetryMs`, also a test hook). A reply applies only if it is
  for the view wanted and the provider generation `mapDynN` (bumped by
  Save, which also clears the pending timer) - no late write from the old
  provider. The state (`mapDynAttr`, `mapDynWant`, `mapDynT`, `mapDynZ`,
  `mapDynN`, the retry, `gmSess`) is in the globals block.
- The offline notice names the provider's key as a possible cause
  (or Google's session error) when tiles fail.
- Custom `http://` URLs: an https page can't load them (mixed content;
  only loopback - localhost, 127.x, [::1] - is exempt), so
  `mapMixedBlocked(url, protocol)` makes Save / Test refuse them with that
  reason when the page is https, and a stored one requests nothing and
  shows the reason in the offline notice at once.
- The dialog's Test is invalidated (`setDlgTestN`) by a provider change and
  by any edit of the key or a custom field (`setDlgEdit()`), so a late
  result can't show under settings it didn't test.
- Test: scratchpad t_mapprov.py - headless Chrome over CDP, every outside
  request intercepted (tiles answered with a generated PNG, createSession /
  viewport / Azure attribution mocked, a 401 for a bad Mapbox token): the
  cog's place, every provider's URLs, key encoding, Save validation, Test
  messages, session reuse after a reload, escaped attribution, the custom
  template, junk ids in localStorage, phone width; and (review fixes) the
  zoom limit redraw / stale reply / rect rule, a refused session renewed
  and rate-limited, Save discarding sessions, Azure's static credit +
  retried fetch + antimeridian bounds, no request to the old provider
  after Save, the mixed-content check (via its protocol parameter - the
  test page is http), Test invalidation, the globals

