# Road data store and the Road data part (navigation part A2)

The receiver keeps road data for offline directions in `roads/`: the user
adds an OpenStreetMap extract (`.osm.pbf`) from the page, the receiver
compiles it into a road file (`<id>.kroads`) with the importer, and the
router (part B) reads the ready files. The contract is
`navigation.md` sections 5 - 7 (rules S1 - S18, P1 - P10); this file is
the design as built, the measurements and the test history. Built
2026-12-20 on branch `nav-a2`.

Files: `src/roads_store.cpp`, `include/roads_store.hpp`; the route in
`src/networking/websocket_server.cpp`; the command hook, the connect sync
and the query list in `src/control_handler.cpp`; `roads::start()` /
`roads::stop()` in `src/main.cpp`; the `ROADS_*` constants in
`include/config.hpp`; the page's "Road data" part in `kraken_doa.html`
(OFFLINE MAPS section, `rd*` functions, `offRoadsOpen()`).

## 1. The store as built

**One store thread** owns the folder, the queue and the importer. The uWS
loop never touches the disk except through the upload thread; it only
posts jobs (`ROADS_DEL`, `GET_ROADS`) and reads the cached state message.
State lives in one map of regions under a mutex; each region has a job
(`uploading`, `queued`, `preparing` or none) and maybe a road file. The
page's `state` is the job's, else `ready` with a file, else `failed` with
its `why`.

**Uploads** (`POST /roads_upload/<name>`, rule S4). The gate is the
Offline maps routes' (`om_allowed`: `X-Kraken-Offmap: 1`, Host / Origin,
the API token), then the name, the length and the room are checked before
a byte is read. The first bytes are looked at in memory on the loop thread
(at most 4 + 65535: the BlobHeader length and its `OSMHeader` type), so a
wrong file is refused with 415 after the first 16 - 64 kB. The body goes
to a detached writer thread through a queue: the socket is paused above
16 MB queued and resumed below 4 MB. The writer writes `<id>.upload`
(`fopen "wbx"`), flushes it to the disk (`fdatasync`), checks the length
and renames it to `<id>.osm.pbf`; only then is the region queued and the
request answered 200. A cut, a refusal or a delete removes the partial
file and the row (or puts a ready row back).

A refusal before the body has ended (every check below, the 415, a delete
in the middle) is answered at once, and the rest of the body is read and
dropped before the connection is closed. A browser's `fetch` reads no
answer before it has sent the whole body: a connection closed under it is
a network error, and the page could only say "the connection ended". A
client that reads early (curl) stops at the answer. Only a request whose
length is unknown is closed at once.

Checks, in this order: the name (400), no length (411), the store not
running (503), another upload running (503, `Retry-After: 1`), this id
busy (409), 16 regions (503), the room (507). The room counts what the
queued and preparing extracts still need: free - sum(extract x (factor -
1)) must be at least length x 2.5 + 512 MB (A1 measured the extract plus
the importer's peak on disk at 2.22 x the extract at a small memory
budget). Free space is read by the
store thread once a second.

**The importer** runs as a program (rule S8): `KRAKEN_ROADS_IMPORTER`, else
the receiver's own executable, with
`--roads-import roads/<id>.osm.pbf roads/<id>.kroads.part --name <id>
--mem-mb <RAM / 4, 128 - 2048> --tmp roads/tmp-<id> --threads 1`, at idle
priority, its stdin closed, its process tree killed on a stop. Only
stdout's `progress <stage> <pct>` and `error <sentence>` lines are used;
lines past 4096 bytes are dropped, the `done` line is not trusted (the
figures come from the file's preamble). stderr is read and dropped except
its last line (for the log). A result counts only when the program exited
0 and the `.part` file's preamble reads well (`roads::preamble_read`).

Progress: the four stages weighted 17 / 53 / 29 / 1 (one constant; the
importer's stages on New Zealand's extract, A1's measurement); a figure lower than the last one, or an
earlier stage, is ignored; the whole is capped at 99 until ready. A
progress broadcast goes out at most once a second; a state change goes out
at once.

**Attempts** (rule S9): `<id>.try` holds the count, written before the
importer starts. A clean stop of the receiver puts the count back (rule
S14). At the start a count of 2 means the importer died twice with the
receiver: the extract is deleted and the row fails with "Preparing stopped
twice - add the file again".

**A watch** stops an importer whose progress stands still for 30 minutes
(`KRAKEN_ROADS_SILENCE_S` overrides it, for tests): "Preparing made no
progress - add the file again". The contract does not ask for this; see
the proposal in section 5.

**The folder** (rule S11) is looked at on start and on every `GET_ROADS`:
leftovers of a cut run (`*.upload`, `*.kroads.part`, `*.tmp`, `tmp-*/`)
are removed at the start only; `<id>.kroads` files become ready rows or
failed rows with rule F3's sentence; a hand-put extract is renamed to its
rule S2 id (`<id>.osm.pbf` is taken as is, so an id may end in `-latest`)
and queued, oldest first; a ready file removed by hand loses its row after
the release hook.

**The release hook** (rule S15) is called on the store thread, and waited
for, before a ready file is replaced or deleted and after a ready file
vanished. It is not called for a bad file (nothing maps it) or a failed
replacement (the old file stays).

**Commands** (rule S13) come through `ControlHandler::apply_command`
before the playback gate: `ROADS_DEL` only from the page's own socket and
never from the settings replay; `GET_ROADS` from anyone, coalesced (200 at
once give a few dozen broadcasts). A refusal with a usable `req` is
broadcast as an `ack` with `ok: false`; without one nothing is broadcast.

## 2. The page's Road data part

At the end of the Offline maps panel (`<div id="off-roads">`), drawn by
`rdHtml()` from the last `{"roads":...}` and this page's own upload. It is
not drawn until the receiver has sent a `roads` state (an older receiver:
no part). Rows are keyed `r:<id>` for `offMorph`, so a progress update
keeps focus and the open `?` tip. Buttons: Show (fits the map to the
bbox), Delete (asks with P1's words through `uiConfirm`), Cancel (aborts
this page's own `fetch`, or sends `ROADS_DEL`); Add file (a hidden file
input), Get an extract (a link to Geofabrik's download page in a new tab).
A refusal shows the receiver's sentence under the list until the next
action. Every text from the receiver or the file is escaped.

`offRoadsOpen()` (rule P10) opens the map if it is not shown (not in drive
mode), opens or unfolds the Offline maps panel and scrolls the part into
view; it returns false before the receiver's states have come.

## 3. Measurements

Machine: i7-11800H, 16 threads, 31 GB RAM, NVMe, Linux 6.8; the TEST
receiver with the stand-in importer; 2026-12-20.

| What | Result | Output |
|---|---|---|
| New Zealand (408 MB) upload over loopback, full speed | 0.7 - 2.0 s (200 - 600 MB/s); a GET on the loop every 100 ms answered in at most 3.9 ms; RSS +3 MB | `t2_big.txt` |
| The same at 40 MB/s | 10.3 s; 102 GETs, median 0.4 ms, worst 1.6 ms; RSS +20 kB; the extract byte-equal (sha256) when the importer started | `t2_big.txt`, `t2_samples_40MBs.json` |
| 10 uploads cut at random points (5 closes, 5 resets) | row and file gone within 0.2 s each | `t2_big.txt` |
| A wrong 1 GB upload (zeros, random) | 415 after 32 kB sent | `t1_route.txt` |
| 200 MB on the importer's stderr | drained in ~14 s at 2 ms polls (54 s before the fix in section 4); RSS +0.6 MB | `t4_misbehave.txt` |
| ROADS_DEL with an importer that ignores SIGTERM | child gone after 3.1 s | `t4_misbehave.txt` |
| Receiver stop with such an importer | 3.6 s | `t4_misbehave.txt` |
| The real importer (integration branch 9d62513b), Fiji 17 MB | ready 2 s after the upload; importer RSS 53 MB; road file 4.7 MB | `t9_real.txt` |
| The real importer, New Zealand 408 MB (`--mem-mb 2048`) | ready 15 s after the upload; importer RSS 660 MB; road file 61 MB; `pct` rising in 15 broadcasts, at most 1 s apart | `t9_real.txt` |

## 4. Test history

All tests are scripts in the job's scratch (not in the repo): a TEST build
with ports moved to 28200 - 28206, a stand-in importer (Python) whose
behaviour a control file sets, and a headless Chromium driven over CDP.
Each output starts with the commit it ran on.

1. The route: the gate's order, 23 file names against rule S2, 411, 415
   (1 GB of zeros, of random bytes, a renamed MBTiles file), 507 at the
   rule S6 boundary, 409 in each busy state, 503 for a second upload and a
   17th region.
2. A big upload and cuts (above).
3. The state machine: the importer's arguments, 14 failures (exit codes,
   crashes, no file, lying `done`, each bad preamble), the queue's order,
   progress never falling and at most once a second, `seq` and `ack`, a
   ready region added again (kept when the new one fails), restarts (clean
   stop: count taken back; kill -9 twice: refused), leftovers, hand-put
   files.
4. A misbehaving importer: garbage on stdout, long and control-character
   error lines, never ending (silent, spinning, ignoring SIGTERM), 200 MB
   of stderr.
5. Commands: ROADS_DEL in every state, from a non-page caller (a TEST
   build's `TEST_NONPAGE:` runs a command as the assistant's tools do),
   bad JSON / req / id, GET_ROADS coalesced.
6. The release hook and `ready()` (a TEST build sets a hook that records
   and sleeps 1.5 s; `TEST_READY` prints `ready()`), and the log lines.
7. The page, in a fresh Chromium profile with a fresh `doa_settings.json`,
   by clicks and keys: Layers -> Tools -> Offline maps -> Add file (Fiji
   through the file chooser) -> Uploading -> Preparing -> ready -> Show
   (the box fits 0.85 of the view) -> reload -> Delete (P1's question) ->
   row and file gone. Also: Cancel while uploading and preparing, a wrong
   file, a failed compile, early refusals (503 busy, 16 regions), a second
   page that only watches, the phone layout (400 x 800) and the narrowest
   panel, keyboard only, HTML in names and `why` shown as text, every P1
   text compared with the contract's table, P6's `beforeunload`, P10
   (closed, folded, open, map hidden, drive mode, phone), an older receiver
   (no part, no error).
8. The Offline maps panel's other parts (open / fold / close, Map source,
   This view, Find, the MBTiles refusal, "Nothing saved yet") on the page
   before the Road data part and after: the same results.
9. The real importer (built from the integration branch, given as
   `KRAKEN_ROADS_IMPORTER`): Fiji and New Zealand to ready; the importer
   killed with SIGKILL in the middle: failed, nothing of the attempt left.

Found and fixed while testing:
- A hand-put `<id>.osm.pbf` whose id ends in `-latest` was renamed and
  lost the suffix: the store's own name is now taken as is.
- The importer's stderr was read only when stdout woke the thread (one
  64 kB read per 100 ms): 200 MB took 54 s and held the importer back.
  Now the thread looks again after 2 ms while stderr has data.
- A refused ROADS_DEL without a usable `req` broadcast an `ack` with an
  empty `req`; now nothing is broadcast.
- The watch's sentence said the minutes; now it says what to do.
- Refusals closed the connection before the body was read: Chromium
  reported a network error, so the page showed "the connection ended"
  instead of the sentence (found by the page tests; curl-style tests
  could not see it). Now the body is read to its end first.
- The page sniffs the file's first bytes itself (the receiver's test), so
  a wrong file is refused before it is sent.
- `offRoadsOpen()` in drive mode returned true and showed nothing (drive
  mode hides the map's panels): it now leaves drive mode first.
- After a keyboard Delete or Cancel the focus fell to the page: it now
  goes to Add file.

Mutants (each seen caught by its test): hook not called on replace / on
delete; the space factor or the reserve dropped; the queue by id; progress
allowed to fall or reach 100; ten broadcasts a second; a third try; a
stop counted; leftovers kept; ROADS_DEL from anyone; an ack without a req;
any first bytes taken; `-latest` kept; 17 regions; a slow kill; no watch;
control characters kept; slow stderr; the partial upload kept; a refusal
that closes at once; the old stage weights; the space factor 2.0; a
leftover `<id>.kroads.part.tmp` kept; Show without the turn across 180. The page's checks were run against six broken copies
of the page (texts changed, no escaping, wrong fit, fold broken, Cancel
asking, no `beforeunload`, the part on an old receiver, ...): each caught.
A first pct-to-100 mutant was not caught because the state's own clamp to
99 hid it (an equivalent mutant); the stand-in now also holds its
progress after a fall and at 100 so a broadcast samples it.

## 5. Not done, not verified

- A region across the 180th meridian: the importer will send a box with
  min lon > max lon; the store passes it through as it is and Show fits
  it the short way round (tested with a hand-made preamble). Until then
  such a region has the box -180 .. 180 and Show fits the whole width.
- Not verified: Windows' file rules (rename over an open file, the
  release hook's need), a Pi's SD card (fdatasync of 400 MB, the free
  space check's timing; the importer's times there), a phone's real file
  picker, Safari, the real importer as the receiver's own executable
  (merged; here it ran as a separate build), playback (rule S16
  holds by the hook's place before the playback gate; not run).
- The 30-minute watch is an addition; the contract could ask the importer
  to print progress at least once a minute and fix the watch at 10
  minutes.
- A failed replacement of a ready region leaves the ready row without a
  word; the contract has no `why` for a ready row.
