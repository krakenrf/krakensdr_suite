# Road data downloaded by the receiver (navigation, section 6a)

The receiver downloads an OpenStreetMap extract (`.osm.pbf`) from the
extract server (Geofabrik) on a page's command, then prepares it exactly as
an uploaded one. The page's Road data part gets a region search and
Download. The contract is `navigation.md` section 6a (rules S19 - S42,
P11 - P24); this file is the design as built, the measurements and the
tests. Built 2026-12-21 on branch `nav-h`; rules S35 - S42 and P22 - P24
(after the review) on branch `nav-h2`, section 6.

Files: `src/roads_fetch.cpp`, `include/roads_fetch.hpp` (the catalogue,
`here`, the outline, HEAD, the download); `src/roads_store.cpp` /
`.hpp` (the `downloading` job, names, `cut`, the room check shared with
uploads); `src/https_client.cpp` / `.hpp` (`https::stream`, a GET / HEAD
with its body to a callback); `src/networking/websocket_server.cpp`
(`send_to_page`, the upload routes' idle timer); `include/config.hpp`
(`ROADS_CATALOG_*`, `ROADS_GET_*`, `ROADS_UPLOAD_IDLE_S`); the page's
Road data part in `kraken_doa.html` (`rd*` functions).

## 1. The receiver

**Threads.** One **fetch thread** (roads_fetch.cpp) does the catalogue
and `ROADS_CAT` / `ROADS_ASK`, one job at a time from a queue of at most
64; a download (its HEAD too, rule S35) runs on a thread of its own. Rule S19 says "on the store's own thread": done differently, so that
the importer's jobs and `ROADS_DEL` never wait behind a network fetch (a
fetch can take a minute to time out). The store thread is untouched; the
download hands its result to the store with `download_begin` /
`download_total` / `download_end` (under the store's mutex), and from
`<id>.osm.pbf` on it is an upload's path.

**Commands** are parsed on the uWS loop (req, id, at; the pull reader of
section 2), refused there when they are not from a page's own socket
("Only the page's Road data panel can download road data") or malformed,
and posted to the fetch thread. `ROADS_CAT` / `ROADS_ASK` are answered to
the asking page alone: `WebSocketServer::send_to_page(page, json)`, keyed
by a serial each socket gets at its open (never reused); the map from
serial to socket and the send live on the loop thread only, the fetch
thread posts with `loop->defer`; a page gone by then gets nothing (tested:
page A asks and closes, page B opens and gets nothing). `ROADS_GET`
answers with the `roads` broadcast's `ack`, as `ROADS_DEL`, at once
(rule S35, section 6). A request id
that is not 1 - 32 letters and digits ("a-b") is refused "Bad request",
nothing done, logged ("Road data: refused ROADS_CAT - Bad request"); a
`ROADS_CAT` / `ROADS_ASK` is still answered to its page, with `"req":""`
(as `NAV_*` answer a bad req with their state), a `ROADS_GET` gets no ack
(as `ROADS_DEL`).

**The catalogue** (rules S19, S20). Fetched with `https::stream` into a
string capped at 16 MiB (a larger `Content-Length` is refused before the
body), read, kept in memory and written as `roads/catalog.json` (tmp +
`fs_replace`): the receiver's own FeatureCollection with a `"kraken"`
member `{src, fetched_ms}` and only the fields it uses (3.66 MB for the
real index). A copy younger than 7 days (`ROADS_CATALOG_MAX_AGE_S`) is used without a request; an older
one when the fetch fails (`stale`); a failed fetch is not tried again for
60 s (`FAIL_GAP_MS`: a page's every focus does not hit the server). A copy
of another address (the override changed) is not used. Entries: `id` at
most 100 characters and already clean text, `name` and `parent` cleaned as
other names (the index's own `<br />` in 22 names, e.g. "Województwo
dolnośląskie<br />(Lower Silesian Voivodeship)", becomes a space first) (control and bidi characters out, at most 100 characters),
`urls.pbf` `https` on the catalogue's host and port, the store id a
portable file name; a duplicate catalogue id or store id is left out; at
most 2000.

**Ids and names** (rule S21). The region id is the catalogue id with `/`
as `-`, then rule S2's cleaning (`us/georgia` -> `us-georgia`). The name
and the catalogue id are kept in `<id>.name` (two lines: the catalogue
id, the name) beside `<id>.kroads`; an extract on the way has
`<id>.name.next`, which becomes `<id>.name` when the import succeeds (a
failed import keeps the old one: the old road file stays in use, rule
S7). `ROADS_FORMAT_VERSION` is unchanged: a road file without `.name` (any
older receiver's) loads with name = id and `src` `""`. The start's folder
scan removes a `.name` / `.name.next` whose road file / extract is gone.
An upload of the same id removes the names (it is the user's own file).

**`here`** (rule S22). For `at`: each entry's polygons; inside = inside
the outer ring and in none of its holes (even-odd), across 180 degrees by
walking each ring's longitudes (each next one the nearest of +-360 to the
last, except an edge with both ends on +-180: Geofabrik splits rings
there) and trying the point at x, x - 360, x + 360. A ring's box is
tested first. Sorted by the polygon area (spherical, outer minus holes)
smallest first, then the catalogue id. At most 64.

**The outline** of `ROADS_ASK`: the entry's outer rings, largest first,
at most 500 rings, at most 2000 points in all, a ring at least 4; in
bounded time (rule S40, section 6). Cached per entry. Coordinates `%.5f`.

**HEAD and the room** (rules S22, S23). `ROADS_ASK` sends one HEAD
(redirects followed, at most 3, only to the catalogue's host): `bytes`
from `Content-Length`, `date` from `Last-Modified`; `need_bytes` = the
length x 2.5 + 512 MiB + what the extracts already on the way will still
take (rule S6's sum, the same function as an upload's: `room_locked`);
`fits` false with `why` for the room or the region count.

**The download** (rules S23 - S27, S35). `ROADS_GET` = catalogue ->
entry -> `download_begin` (the refusals that need no request: count,
"Road data "<name>" is being added already", "A download is already
running") -> the `downloading` row (0 %, `bytes` 0) and the ack -> a
thread: HEAD (the room, the length: `download_total`; a refusal makes
the row `failed`) -> GET (`Range: bytes=<held>-` + `If-Range: <ETag, else
Last-Modified>` on a resume) into `<id>.upload`, written as it comes in
pieces of at most 64 KiB (the network is read in the same pieces: S27's
"at most 1 MiB" and "no faster than the drive"), `fflush` + `fdatasync`,
the first bytes tested as an upload's (`sniff_extract`), then
`<id>.osm.pbf` and `queued`. A 206 is checked (Content-Range from the
bytes held, the same total and validator, rule S37), else the file starts from 0; a 200
to a resume, a 416 or a changed identity starts from 0 (logged). 429 / 503:
`Retry-After` (at most 120 s), counted as a break. Other 4xx / 5xx: failed
at once ("The server has no such file (404)", "The server answered N").
The HEAD's failures are the same words with a full stop.
A break (cut, no byte for 60 s, a TLS error) waits 2 s doubling to 60 s;
more than 8 in a row (a block received sets the count back) fail it ("The
download broke off 9 times - try again"). No length: "The server sent no
file size". A redirect off the host or to `http`: "The extract's server
sent it to another address." Every failure removes the part file.

The catalogue's fetch failures, one sentence each (`sentence()`): "The
receiver has no internet connection.", "The region list's server did not
answer.", "The server's certificate can't be checked.", "The server's
certificate is not valid now - check the receiver's clock.", "The
server's answer was not understood." (rule S36), "The region list's
server sent it to another address.", "The region list is too large.",
"The region list was cut off - try again.", "The region list's server
answered N.", "The region list can't be read." ("The extract ..." for a
HEAD).

**Cancel** (rule S25) is `ROADS_DEL`: the download's cancel flag (checked
every 200 ms in every wait: connect, TLS, read, backoff, Retry-After); the
store waits up to 2 s for the thread to give up its slot. A region that
was ready stays ready. A receiver stopped mid-download leaves
`<id>.upload` (and `.name.next`); the next start's folder scan removes
both and there is no row.

**`https::stream`** (https_client.cpp). `https::request` (Send IQ) is
untouched (checked before / after against a stand-in: section 4). The
stream is non-blocking: connect with a timeout, a non-blocking
`SSL_connect`, then `poll` slices of 200 ms (`sock_poll`) with the cancel
flag and the idle limit (rule S42: the steady clock; 1xx answers
skipped); certificate errors only by `SSL_get_verify_result` (rule S36);
a length-delimited, chunked or close-delimited body; `Connection: close`;
no cookie, no referrer, `User-Agent: kraken_doa`. SIGPIPE is blocked in the
fetch and download threads (`block_sigpipe`, `pthread_sigmask`, not on
Windows), `SO_NOSIGPIPE` on macOS.

**Log lines** (rule S29): the list fetched (count, ms), a download
started (MB), retried (why, the wait, n of 8), ended (MB, s), cancelled,
failed (why); never `at`.

**Test-only environment** (not for users; named in the test outputs'
first lines): `KRAKEN_ROADS_CATALOG` (rule S19's override),
`KRAKEN_ROADS_GET_TIMEOUT_S` (a lower no-byte limit),
`KRAKEN_ROADS_BACKOFF_PCT` (the waits between tries in % of rule S24's).

## 2. Reading the 3.5 MB index

A pull reader of its own (`JR` in roads_fetch.cpp, about 150 lines):
objects and arrays walked member by member, strings with `\u` escapes and
surrogate pairs, numbers by hand (no floating-point `from_chars`: Apple
clang 14; a decimal with at most 22 places is one exact division by a
table power of ten - under `-ffast-math` `v / pow(10, n)` came out 1 ulp
low, "180.0" was 179.99999999999997, and Antarctica's ring, which runs
along both 180th meridians, lost its width: `here` found no region south
of 60 S; the meridian test also has a 1e-9 tolerance now), anything not used skipped with a depth limit of 64. Not built on
`geo_address.hpp`'s Json (it builds a tree: the coordinates alone would
be ~150 k nodes). The coordinates go straight into each ring's packed
`double` lon / lat vector with its box and area. Measurements: section 4.

## 3. The page

The Road data part with `"get":1` (rule P11's order): heading and `?`
(the new tip), the regions' rows (or "No road data yet."), the search,
then Get an extract / Add file. The list is asked for (`rdCatNeed`) when
the field first gets the focus or when the directions' question opened
the part (`offRoadsOpen`) - opening the Offline maps panel sends nothing
(rule P12); a failure is asked again on the next focus. While it is on
its way the part says "Getting the region list" under the field; what is
typed meanwhile is answered when it comes (no "No region of that name"
before it). Typing filters in the page
(`rdMatch`: every word typed starts a word of the name or a parent's,
NFD-folded, at most 8, an exact name first, then depth, then name). Enter
with no result: the geocoder (`offGeoUrl`, `offGeoQuery`, `offGeoSlot`:
the page's one pace, `ovGetGeo`: no credentials, no redirect), then
`ROADS_CAT` with that `at`; the place found is said ("At <place>").
Picking (`rdPickRes`) sends `ROADS_ASK`, draws the outline in `offDraw`
(the hook: after the place outline, `ovStrokeSegs`, the same colour and
width) and does not move the map; the outline goes with another pick, the
field emptied, the card's close button, Download, or the panel closed.
The picked card is scrolled into view whole (`scrollIntoView` at the pick
and at ROADS_ASK's answer, with `scroll-margin: 8px` on `.ov-pick`: a
phone's panel is a few rows high, and a button flush with its edge reads
as cut). A suggestion ("At this map view") for a region the receiver has,
in any state, is left out (rule P13); a typed result shows it with its
state under its name ("Ready"); a
picked ready region says "Up to date" unless the server's `Last-Modified`
is more than a day after its `osm_date` ("Newer data of <date>" +
Update). Download lets the pick go and empties the field: the region's
row is the one place that shows the download (with Cancel). Rows show the `name`; Delete's
question names it. With no `get` the part is today's (rule P17). Nothing
is stored (no localStorage).

**Add file on a slow or broken link** (rules S32, S33, P21). The route's
own timer: `us_socket_timeout(.., ROADS_UPLOAD_IDLE_S + 4)` on every
piece but the last, once after the handler returns (uWS arms its own 10 s
then), and after each resume (`resume()` sets 10 s); a paused socket has
none. The +4: the timer counts in 4 s steps, so the end comes 120 - 125 s
after the last byte (measured 121.5 s). The same helper is applied to
`/maptiles_upload` (three lines). An upload ended by the client's side
(gone or the timer) sets `cut` once in the next broadcast. The page tries
again by itself from the start 2 s and 5 s after a failed request
("Trying again" on the row, beforeunload holds meanwhile). A 409 / 503
answer while the receiver's state shows the same id uploading is not a
try: asked again every 3 s for at most 15 s (rule P21) - also on the
first request, because Chrome repeats a POST by itself at once when a
kept connection breaks, and that repeat meets the broken one. A `cut` for
its own id while its request is still open ends that request (a link
silent both ways leaves the browser waiting for minutes; the receiver's
timer has ended it): a failed try. Then "Upload stopped after X of Y MB" (the receiver's last
`cut` for the id) or "Upload stopped - the receiver was not reached", with
Try again (the same File, no picker). A file that can no longer be read:
"The file changed - choose it again."

**A new try takes a stalled upload's place** (rule S34, `upload_begin`).
An upload of the id that is uploading, whose upload got no byte for
`ROADS_UPLOAD_STALE_S` (5) s - nothing waiting for the drive, not all of
it there - is taken: the old one is marked `replaced` (no `cut` for it,
also when its abort handler fires later), its writer thread stopped, its
request answered 409 "Replaced by a new try" with the connection closed
(`Reply::close`); `g_up` is the new one at once under the store's mutex,
so the old thread's end touches neither the row nor the slot, and the new
thread waits for the old one to end (it removes the same `<id>.upload`)
before it creates the file. Before those 5 s: 409 "is being added
already"; another id: 503, as before. The room check runs without the old
one's bytes; a refusal there puts it back.

## 4. Measurements and tests

On the dev machine (i7-11800H, 16 threads, 31 GB), the stand-in extract
server on the same machine (a throwaway CA, the real index of 554
regions, the real Fiji and New Zealand extracts). The test scripts and
their outputs are in the job's scratch (`nav/h/t`, `nav/h/out`).

| What | Measured |
|---|---|
| the real index (2026-12-21) | 3,513,475 bytes, 554 regions, 146 k positions |
| its read (fetch from the local stand-in + parse + `catalog.json`) | 112 - 260 ms (log line "the region list was fetched") |
| memory for the catalogue | +10.5 MB RSS (48.0 -> 58.4 MB), no growth over 50 more `ROADS_CAT` |
| `roads/catalog.json` | 3.66 MB |
| the `roads_cat` answer (554 regions + `here`) | 34,635 bytes (the list 34,539) |
| a `ROADS_CAT` from memory with `here` | median 0.7 - 1.0 ms, worst 3.8 ms (round trip) |
| `ROADS_ASK` (a HEAD at the stand-in + the outline) | 5 - 10 ms |
| the uWS loop during a 20 MB/s download (an HTTP GET every 100 ms, 194 rounds) | median 3.3 ms, worst 7.6 ms (idle: 5.5 / 16.9 ms) |
| `GET_ROADS` (the store thread) in that download | median 0.4 ms, worst 3.8 ms |
| New Zealand (408 MB) from the stand-in, unthrottled | 1 s, then preparing as an upload |
| New Zealand at 30 MB/s through the page (P15 journey) | download 14 s, ready 19 - 20 s after Download |
| Fiji (17 MB): download -> ready | 3 s; the road file equals the uploaded one's but for the build time (9 bytes in the header) |
| an upload's idle end (S32, the sender silent after 2 MB) | 121.5 - 123.1 s after the last byte (rule: 120 - 125 s) |
| Cancel of a download (body, stall, backoff, a Retry-After wait) | acked in 0.02 - 0.12 s; the row and the part file gone |
| the real server (download.geofabrik.de, 2026-12-21) | the index fetched + read in 7.95 s; HEADs of Niue / Nauru / Tokelau 2 - 3 s each (425,687 / 268,043 / 146,245 bytes, dated 2026-12-20); Tokelau downloaded in 4 s, ready 1 s later |

**Pi 4 (estimated, not measured):** the index read is single-threaded
parsing, about 4 - 6 x slower on a Cortex-A72: 0.5 - 1.5 s once a day,
plus the fetch of 3.5 MB (3 s at 10 Mbit/s); memory the same +10.5 MB. A
`here` scan of 554 entries: a few ms. The download writes 64 KiB pieces
and costs little CPU; on a slow SD card the writes pace the network read.
Preparing is the upload's (`nav-road-store.md`).

Tests (scratch `nav/h`; `./build_test.sh` builds the receiver, `./run_all.sh`
runs the suite, `./run_mut.sh` the page and S34 mutants; each check was
seen failing on a mutant build or page, or while it was written):
- `t_wire.py` (73 checks): the catalogue (one GET, no cookie / referer, a
  copy of 6 d 23 h used, one of 7 d 1 h stale with the server failing, the
  60 s gap, 16 MiB, not JSON, odd entries, markup kept as text, an
  untrusted certificate), the download end to end, Range / If-Range / 206,
  a 200 to a resume, 404 / 500 / no length / not an extract, the
  redirects, 503 + Retry-After, a stall, 9 breaks, Cancel in every wait, a
  receiver stopped mid-download, a download and an upload at once, a
  second download, a non-page caller, a bad req, the one-page answer, the
  loop's latency.
- `t_here.py` (13): 2000 random points and 200 near the 180th meridian
  against a plain point-in-ring check, named places (Lesotho's hole, Fiji
  and the Chathams, Antarctica, us/georgia).
- `t_page.py` (41, Chromium, real keys and taps): the panel opened sends
  nothing for 5 s, the field's focus asks once, "Getting the region list"
  with a slow server and the typed text answered after it, the match
  rules, the geocoder once, the keyboard, the outline, Download empties
  the field, nothing stored, no catalogue, markup in a name, 360 x 640
  (the result, Download and the row's Cancel scrolled into view, hit-tested
  with `elementFromPoint`, tapped).
- `p15.py` at 400 x 800, 360 x 640 (touch) and 1400 x 900 (26 each): the
  directions' journey from nothing; after the tap Download's whole box in
  the panel's visible box with 4 px to spare, hit-tested; no suggestion for
  the region once it is the receiver's; Up to date / Newer data + Update.
- `t_s32.py` (21): a slow, a silent and a stalled sender, Cancel, an
  MBTiles upload; S34: a new try 6 s after the last byte taken (the old
  request answered 409 and closed, no `cut`), at 2 s refused 409 with the
  first going on, another id 503.
- `t_p21.py` (27, the page through a proxy that slows, stalls, cuts, drops
  one side, black-holes): Trying again, Upload stopped after X of Y MB, Try
  again, a restart, a changed file, Cancel; a link the receiver has not
  seen break ready in 8 s through S34; a black hole ready 126 s after the
  start (the receiver's timer, its `cut`, the page's new try).
- `t_p17.py`: A (7) the page on a1df3be5's receiver = a1df3be5's page word
  for word; B (3) a1df3be5's page on this receiver: no row and no error
  during a download, the row when the file is there.
- `sendiq/run.sh`: Send IQ's requests and results before / after the same.

## 5. Not done, not verified

- Only one extract was downloaded from the real server (rule S31's
  allowance: the index, three HEADs, one extract under 2 MB); every other
  test used the stand-in.
- Not run on a Pi; the Pi figures above are estimates.
- No Windows or macOS build (no MinGW / zig on the dev machine): the new
  code uses the compat layers (`sock_*`, `fs_replace`), `int64_t` sizes,
  no floating-point `from_chars`; `pthread_sigmask` is under `!_WIN32`.
- Not tested: a captive portal or a proxy that rewrites TLS (they end as
  the certificate sentence), a server that sends a different file under
  the same ETag, a full disk while downloading (the write error path
  fails the download; the room check before it is the upload's).
- On a phone the map's DF card covers the panel's lower rows: the
  results, Download and Cancel are scrolled clear of it (tested at 360 x
  640 and 400 x 800), but a long result list scrolls under it.
- S34's "no `cut` for the replaced upload when its abort handler fires
  later" is defensive: a mutant without it was not caught (the replaced
  request is answered and closed, so uWS does not call its abort handler
  in the tests).
- A black-holed upload is ended only by the receiver's 120 s timer: the
  page cannot see the link die before the receiver does (S34 helps once
  the browser sees the break, as with a reset).

## 6. After the review (rules S35 - S42, P22 - P24)

Built on branch `nav-h2` (2026-12-21) after an independent review of
ca53f188. The review's wire tests (adapted to other ports) were run on
ca53f188 and on this build; each rule's test was also run against a
mutant build with that rule's fix taken out (section 6.3).

### 6.1 The wire (rule S35)

`ROADS_GET:{req, id}` is answered by the `roads` broadcast's `ack` at
once, before any request goes out:

- refused (`ok` false, `error` the sentence): not from a page's socket,
  malformed, the id not in the catalogue ("No such region in the
  list."), the region count, a region of that id on the way, a download
  running, three downloads still stopping ("The last download is still
  stopping - try again.", rule S38). Without a catalogue in memory the
  command waits on the fetch thread for it, then is answered the same
  way (the list's own failure is the refusal).
- taken (`ok` true): the region's row is in the same broadcast,
  `downloading`, `pct` 0, `bytes` 0 (a region that was ready keeps
  `ready` and shows the download as before). The download's thread then
  sends the HEAD: its length gives `bytes` (`download_total`); no length,
  the room (rule S6), a 404, a certificate, a redirect off the host or a
  deadline make the row `failed` with the sentence, through the same
  `download_end` as a failed GET (a region that was ready: `ready` with
  `why` "Old file kept: ...", rule S26).

`ROADS_DEL` of a downloading id (Cancel) works from the ack on: during
the name lookup, the connect, the handshake and the HEAD.

### 6.2 Design

- **Name lookup** (`resolve()`, https_client.cpp): `getaddrinfo` on a
  detached helper thread, the caller waiting in 200 ms slices on the
  cancel flag and the deadline. Given up, the caller leaves the result to
  the helper (a shared slot with a `left` flag; the helper frees it). No
  thread to be had: the lookup runs inline.
- **Certificates** (rule S36): after a failed `SSL_connect`,
  `SSL_get_verify_result` alone decides: dates (`CERT_NOT_YET_VALID`,
  `CERT_HAS_EXPIRED`) or another verdict; otherwise an EOF / syscall
  error is a break (tried again) and other bytes are "not understood"
  (`not_http`). A head too large, a bad status line, a bad
  `Content-Length` or a 101 is `not_http` too.
- **Deadlines** (rule S40): `StreamRequest::deadline_ms` (steady ms) for
  the whole request and `head_timeout_s` for the connect, handshake and
  head (the no-byte limit: a head dripped a byte at a time ends too).
  The list: `ROADS_CATALOG_TIMEOUT_S`; a size request's chain of
  redirects: `ROADS_ASK_TIMEOUT_S`; the download's HEAD the same; a
  download's GET has no deadline (only the no-byte limit and its
  breaks).
- **Reading the list** (rule S40): the coordinate reader and the feature
  loop look at the stop flag; a name or parent is cut to 800 bytes and a
  catalogue id to 101 before the one-pass `<br>` replace; duplicate store
  ids through a `std::set`.
- **The outline** (rule S40): more than `ROADS_OUTLINE_IN_MAX` points:
  the bounding box of all outer rings (each shifted to the copy of the
  largest ring's 360 degrees). Otherwise the rings are thinned by an even
  stride to at most 10,000 points, one Douglas-Peucker pass gives every
  point a weight (its distance, never more than its parent span's), and
  the heaviest points up to 2000 are kept (`nth_element`). The first and
  closing point, the point farthest from the first and the point
  farthest from that line are always kept; a point nearer its line than
  1e-6 degrees is dropped (a square drawn with 40,000 points is 5).
- **The saved list** (rule S41): coordinates with 7 places, trailing
  zeros dropped; if the text is still over what the loader takes (32
  MiB), every 2nd, 4th, ... 64th point of each ring, then no outlines (a
  log line says so). A saved copy that is not used logs one line: too
  large (checked before it is read), not JSON, another address, no
  usable region.
- **A thread left behind** (rules S38, S39): the module's state lives in
  a `State` that is never freed (a function-local pointer), and every
  touch of the loop, the store or the page after `stop()` goes through
  `gated()`, which `stop()` closes. A download holds its part file only
  through `own()`: under `Download::fmu` and only while not `abandoned`;
  `ROADS_DEL` waits 2 s for the thread, then sets `abandoned` (the row
  and the files are the store's again, a log line says so). At most 3
  download threads live at once (`DL_LIVE_MAX`).
- **Stopping** (rule S39): the cancel flags set, the queue emptied, then
  at most 3 s for the fetch thread (joined if it ended, else detached)
  and the download threads; the gate closed; a log line names what was
  left.
- **A resume** (rule S37): `If-Range` carries the strong ETag, else
  `Last-Modified`; a 200 and a 206 go through the same `same_file()`
  (the ETag if one is held, else `Last-Modified`), a 206 also needs
  `Content-Range` from the bytes held and the same total.
- **Smaller points** (rule S42): 1xx answers skipped (at most 8; 101 is
  not HTTP); `Content-Length` and the HEAD's length overflow-safe (too
  large: no length); `now_ms()` on `steady_clock`; `is_finite_value()`;
  `sock_loopback_fast_refuse` only for 127/8 and ::1.
- **The page**: `rdGo` asks "Replace "<name>"?" (Delete's dialog) when
  the row of that id has another `src` (P24); results and the pick look
  the row up by `src` (`rdOwnRow`), so a state word shows only for the
  same origin; the page's own row (`rdGet`) goes at the ack or after 15 s
  (P22); Enter after a failed place search asks again (P23).

### 6.3 Measurements and tests

On the dev machine against the review's stand-in (the job's scratch
`nav/h2/t`, outputs in `nav/h2/out`). "ca53f188" is the reviewed build,
"mutant" a build of this branch with that one fix taken out
(`nav/h2/mutate.py`, `pagemut.py`); ca53f188's counts are of the review's
versions of the tests where this branch changed a check.

| What | Measured |
|---|---|
| `ROADS_GET` ack while its HEAD waits 6 s | 0.00 s at the wire (ca53f188: 6.03 s, a refusal); 0.6 s on the page, click included |
| Cancel during a 12 s name lookup / during the HEAD | acked in 0.16 s / 0.02 s, nothing sent after it |
| the receiver's stop during a 20 s name lookup | 0.8 - 1.5 s (mutant s39: 18.9 s) |
| the worst 16 MiB lists (9 shapes) | 0.05 - 0.92 s (mutant s40a: no answer in 60 s) |
| an outline of 100,000 points / 100,001 points | 0.01 s, 764 points / the box, 0.00 s (mutant s40o: 17.5 s) |
| a size request whose head drips a byte per 2 s | answered at 30.0 s (mutant s40d: 60 s, never by the chain) |
| the list dripped 2 kB per 2 s | answered at 120.0 s |
| a saved list of 15.4 MiB (2.7 M positions) | loaded at the next start, no request (mutant s41: 56.6 MiB, not loaded) |

Tests, each with its mutant (caught = the test fails on it):

| Test | Rules | This branch | ca53f188 | Mutant caught |
|---|---|---|---|---|
| `t_s35.py` (ack, row, failed rows, Cancel, refusals, Update refused) | S35, S26 | 7 / 0 failed | 4 failed | s35 (via `t_head`) |
| `t_head.py` (no length at the HEAD) | S35 | 3 / 0 | - | s35: 2 failed |
| `t_tls.py` (a close, reset, plain HTTP at a resume's handshake) | S36 | 5 / 0 | 5 failed | s36: 5 failed |
| `t_misc.py` (no internet, portal, clock behind, the saved copy, ids) | S36, S41 | 19 / 0 | 5 failed | s36d: the clock sentence |
| `t_index.py` (hostile indexes; "not understood") | S36, S40 | 36 / 0 | 4 failed | - |
| `t_dl.py` (resume, 206, 1xx, odd HEADs) | S37, S42, S35 | 33 / 0 | 2 failed | s37: a mix of two files; s42: "answered 103" |
| `t_stuck.py` (a slow lookup: stop, Cancel, Add file, Download again) | S38, S39 | 7 / 0 | 3 of 5 failed | s38: the Add file 500; s39: stop 18.9 s |
| `t_block.py` (one answer keeps the fetch busy) | S40 | 7 / 0 | 4 failed | - |
| `t_s40.py` (worst lists, outlines, deadlines, the saved list) | S40, S41 | 22 / 0 | - | s40a, s40o, s40d, s40h, s41, s41l |
| `t_life.py`, `t_where.py`, `t_hammer.py` | S19 - S30 | 21, 45, 2 / 0 | 1 failed (life) | - |
| `t_pg.py` at 1400 x 900 (mouse) and 400 x 800 (touch) | P22 - P24, S35, S36, S26 | 18 / 0 each | S35 2, S36 1 failed | p23, p24a (2), p24b |
| `t_pg.py` P22 on the ca53f188 receiver (its ack after the HEAD) | P22 | 3 / 0 | - | p22: the row stays |

ASan + UBSan build: `t_life` 22, `t_hammer` 3, `t_dl` 34, `t_index` 70,
`t_stuck` 7, `t_block` 7 checks, 0 failed, no sanitizer line in any
receiver log.

Checks of the earlier tests changed for rule S35 (the ack at once, the
refusal on the row): `t_where`'s redirects and certificates of a
`ROADS_GET`, `t_head`'s no-length `ROADS_GET`, `t_dl`'s `head_huge`,
`head_19`, `head_neg` (failed rows now), `t_where`'s certificate turn
(waits for the GET's body), `t_block` (a); `t_misc`'s stale copy ages
(7 days), its ids case (the Download is taken, the region gets the
catalogue's name and `src`; the question is the page's, P24).

### 6.4 Not verified

- No Windows or macOS build: the helper thread uses `std::thread` (both
  have it), `IN6_IS_ADDR_LOOPBACK` and `getaddrinfo` are in the
  headers `https_client.cpp` already used for both; read, not compiled.
- Rule S42's steady clock and the loopback-only fast refuse: by reading
  (no test can see them on Linux).
- `t_s40.py` was not run on ca53f188 (the review's own tests show the
  slow cases there); its limits were seen failing on the mutants.
- A thread left behind after a stop is not joined: the process exits
  with it detached (the gate keeps it from touching anything; no
  sanitizer report in `t_stuck`).
