# Directions on the page (part C)

The page side of offline turn-by-turn directions: where directions start,
the route on the map, the Directions panel, drive mode's Navigate, Voice,
turn card and Pick on the map, the step sentences, units and the spoken
directions. The contract is *navigation.md* section 10 (rules C1 - C24) and
the wire format in sections 8 / 9. This file holds how the page does it, what
was decided where the contract left it open, the measurements and the tests.
Built 2026-12-20 against fixtures of the receiver's messages (part B did not
exist yet).

## Where it is

`kraken_doa.html`, section `🧭 NAVIGATION` (just before `🚗 DRIVE MODE`).
Hooks outside it, each marked 🧭:

- the globals block: `nav`, `navRt`, `navPend`, `navPick`, `navShowAt` (read
  by `mapDrawNow`, the map's press code and `driveFree` before the section
  runs);
- the message dispatcher: `msg.nav` -> `navOnNav`, `msg.nav_route` ->
  `navOnRoute`, both in the `else if` chain; `msg.roads` -> `navOnRoads`
  **before** the chain (after `msg.subscribed`) and without `return`, so the
  Offline maps panel's own Road data line in the chain still gets the
  message. `navOnRoads` only records whether a region is `ready`;
- `mapDrawNow`: `navDraw(c)` after `rgDraw(c)`, before `rdfDraw(c)` (under the
  DF overlays, above the base map and the tools' drawings);
- the map's press code (`mapInit`, the `pointerup` branch): `navPickAt`;
- the map's menu (`mapMenuOpen`): `navMenuItem()` first; the marker panel
  (`mkRender`), the search pin's popup (`srchPopupHtml`), the DF panel's
  VFO lines (`rdfRenderPanel`): `navBtnHtml(...)`;
- `AudioEngine.setVolume`: the `duck` factor;
- drive mode: `DRIVE_BTNS` / `driveBtnBox()` (the ten old buttons' box) in
  `driveFree` and `driveLayPlace`, the turn card in `driveFree`,
  `navCardRender` in `driveEnter`, `navDriveSync` in `driveSync`, the popover,
  the pick and the strip closed in `driveLeave`, the strip placed in
  `driveLayout`;
- markup: `#map-nav` in the map's top-left column (`.map-tl`), the turn card
  `#dv-turn`, the buttons `#dv-nav` / `#dv-voice`, the popover `#dv-nav-pop`,
  the strip `#dv-strip` in `#drive-hud`; icons `navigate`, `tn-*` in the
  sprite (*icons.md*).

`Open Offline maps` (rule C1's question) calls `offRoadsOpen()` when that
function exists (the Road data part's), else opens the map and the Offline
maps panel the way the page does (`mapToggle(true)`, `rpShow('map')`,
`offToggle()`).

## How it works

- **Nothing optimistic** (rule C17): every control sends a command and waits;
  everything drawn comes from the last `nav` and the route it names. Nothing
  of a destination is stored; only `kraken_nav_units` and `kraken_nav_voice`.
- **Messages are checked** (`navClean`, `navRouteMake`, `navStepOf`): a field
  of the wrong type is as if absent; a `nav_route` whose line is odd, empty,
  one point, not whole numbers or beyond +-90 / +-540 degrees is dropped
  whole; a step of an unknown type or with `at` outside the line is dropped
  (the others kept).
- **Routes** (rules G6, C18): `navRt` is the route the last `nav` names;
  a `nav_route` not yet named waits in `navPend` (one, the highest id).
- **Feedback** (rule C19): `navFb` = the control pressed last (`menu`,
  `mk:<id>`, `pin`, `df:<vfo>`, `drive`, `panel`): busy at once (disabled,
  `aria-busy`, a spinner), then the `ack` with its `req`: ok closes the map's
  menu, a refusal's sentence shows under that control (the strip in drive
  mode). No answer in 10 s: "No answer from the receiver".
- **The question** (rule C1): only outside drive mode, only when a `roads`
  message said no region is ready (`navRoads === false`; an older receiver
  that never sends `roads` is not asked).

### The step sentences (rules C6, C7)

One table, `NAV_SENT` (type -> function of the step and `{name, gap,
spoken}`), used by the panel (`navSentence`), the turn card (`navShort`: the
road's name or "Exit 23B" / "2nd exit", else the sentence) and the voice
(`navSayText`). Units: `navDist` (shown), `navSay` (spoken), `navTime`.

Choices where the contract is silent:
- shown: from 995 m "1.0 km" (the rounded metres would be 1000); in miles
  feet until the rounded feet reach 528 (0.1 mi), so "500 ft" is followed by
  "0.1 mi"; never "0 m" (at least 10 m / 50 ft);
- spoken miles: feet below 1000 ft rounded, "a quarter mile" to 0.375 mi,
  "half a mile" to 0.75 mi, then the nearest half mile ("1 mile",
  "1.5 miles"), whole from 10; spoken km "1 kilometre" in the singular;
- `continue` without a name: "Continue"; a `turn` / `keep` without a side:
  "ahead";
- the arrive sentence's name is the destination's (`nav.to.name`).

Rule C7's two later parts (2026-12-20, `navFmt`, `navArriveSoon`):
- **Lists from the map**: `dest`, `ref`, `exit_ref` are split at ";",
  trimmed, empty and repeated parts dropped; shown joined with " / " (a dest
  its first three), spoken a dest's first two joined with " and ", a ref's /
  exit_ref's first. The panel, the card and the voice all go through
  `navSentence` / `navShort`, so a ";" is never shown or spoken.
- **An arrival not yet reached**: "you arrive at <name>" - the card's name
  line while the arrival is next, the spoken far / near / now, and after
  "then" ("Turn left onto X, then you arrive at Depot."). "You have arrived"
  and the side only in the arrive say (and the panel's list row, which
  describes the step).
- **Going the wrong way** (rule C25, the receiver's `nav.back`, rule G23):
  while `back` is true and the state is `guiding`, the card shows the
  U-turn arrow (mirrored where traffic keeps left) and "Make a U-turn" in
  the distance's place, no name and no `then`, the "12 km · 14 min" line
  stays; the panel has the same line under the state. Any other state wins
  (off route shows off route). The `back` say is spoken "Make a U-turn when
  you can." A `say` of a kind the page does not know is kept (its `n` moves
  the mark) and never spoken (`NAV_SAY_KINDS`).

### The voice (rule C8)

- **Once per say**: `navVoice.said` holds the highest `n` seen; a `say`
  whose `n` is higher is spoken, unless Voice is off or the state is
  `off_route` / `no_position` / `failed` (its mark is still taken, so it is
  never said later). The first `nav` on a new socket (`ws !== navConn`) only
  sets the mark.
- **What cuts what**: a new say cancels the one being spoken
  (`speechSynthesis.cancel()`) and speaks; Voice off, the navigation's end,
  the tab hidden (`visibilitychange`) cancel and bring the audio back
  (`navHush`). Each utterance has a generation number: a late `end` of a cut
  one changes nothing.
- **The voice**: English (`lang` en / en-*), scored local (8) + the
  browser's own language (4, else en-US / en-GB 2) + the default (1); chosen
  again on `voiceschanged`. No voices yet: nothing is spoken (that say is
  not queued); the Voice controls say "No voice on this device".
- **A browser that needs a press first** (Chrome): every press on a start
  control or Voice speaks one empty, silent utterance (`navPrime`), which
  unlocks speech for the page.
- **The radio lowered**: `audioEngine.duck` = 0.25 and its gain ramped to
  `volume * duck` in 150 ms; `setVolume` keeps the factor, so a volume moved
  meanwhile stays a quarter. Back (ramped) on `end`, `error`, a cut by Voice
  off / Stop / the tab hidden, and by a time limit from the sentence's
  length (2.5 s + 0.45 s a word, at most 30 s) when the browser reports no
  end. The audio switched off meanwhile (`FM:0`) does not touch the engine:
  the gain returns all the same.

### The route on the map (rule C2)

`navDraw`, from `mapDrawNow`: the line ahead of the position in `--ac-l`
(dark base: the plain grid, the satellite) or `--ac` (light base: street /
saved / vector tiles drawn in the last 2 minutes - the range rings' test)
over a `--s0` casing; behind the position thinner and at half opacity; a
dashed line from the route's end to the destination when `end_gap_m` > 20;
the destination's mark (half opacity when `to.stale`); the next step's
point; a ring for 4 s on a step pressed in the panel.

**Cost**: the line is projected once (`navRouteMake`). For each whole zoom
level it is thinned once (a point kept when more than half a pixel from the
last kept, every step's point kept) and cut into runs of 64 points with
their boxes; a frame draws only the runs in view. The position on the line
is searched only between the steps around `nav.next` (`navProgress`).
Measured (test 4, `out/t4_pan_times.json`), a 100,000-point route, 120 pans
each, frame time of `mapDrawNow` in ms (median / 95th percentile):

| Zoom | no route | 100,000 points |
|---|---|---|
| 9 | 0.4 / 0.6 | 0.6 / 0.9 |
| 12 | 0.4 / 0.5 | 0.6 / 2.0 |
| 15 | 0.3 / 0.5 | 0.7 / 0.9 |
| 17 | 0.4 / 0.5 | 0.5 / 0.7 |

The first frame at a new zoom level (the thinning) took 3.5 - 8 ms.

### The Directions panel (rules C3, C4, C23)

`#map-nav` in the map's top-left column (the Viewshed panel's pattern):
the destination ("Transmitter estimate" for a followed estimate, else its
name, else the position), the state's words, "4.0 km · 5 min", Stop, the
Voice switch, Units km / mi, the steps (arrow, sentence, the stretch's
length). The top part and the list are separate elements: the top is
rebuilt as its text changes, the list only when the route or the units
change, so its scroll stays; the next step is marked (`aria-current`) and
scrolled into view inside the list - again when the list's height changes
under it (a line more on top, a lower window). The distance / time left only
once there is a route (the receiver sends `left_m` 0 before it). The list
has the sidebar's thin dark scrollbar (Firefox: `scrollbar-color`), not the
browser's white one. A press on a step centres the map on its
point (zoom 15 or closer) and rings it. The cross closes the panel to a chip
"Directions" (the navigation goes on). Opens with each new navigation; never
in drive mode (the map's panels are hidden there).

### Drive mode (rules C9 - C14, C20)

See *drive-mode.md*, "The buttons" and "Sizes". The layout was sent to the
orchestrator before the rest was built (screenshots `layout/`, then
`layout2/` after its two changes: the road's name on a line of its own,
Voice with the `speech` pictogram).

**Pick on the map** - one press told from a pan or a pinch: the map's own
press code already keeps `pan` (one pointer down) and `moved` (more than
8 px on touch, 3 px with a mouse); a second finger turns `pan` to null for
the rest of the gesture. A pick is a `pointerup` with `pan` set, not moved,
not a long press - the same test as the page's click; the branch is the
drive-mode one, before the click branch (which is off in drive mode).

## Tests (2026-12-20)

Scratch scripts (headless Chromium over DevTools against a TEST receiver on
ports 28400 - 28499 with the kit's fake heimdall; outputs carry the commit
they ran on). The receiver's side is `fixtures.py`: a hand-made line of
Auckland's city streets (4 km, 329 points, 16 steps, every type) and the
stream of a drive along it (rule G14's kinds and moments, G9's progress,
G11's arrival), a 100,000-point route; `NVC_LIVE=1` sends the page's
commands to the real receiver instead and checks only what needs no moving
station.

| Test | What |
|---|---|
| 1 sentences and units | every type / mod with and without its parts against a hand-written table; rounding edges; a property test over 0 - 100 km (361,039 values: format, monotone, within the rounding, never 0); the default unit for 11 languages |
| 2 voice | a recording stand-in for `speechSynthesis` (no voices, network only, a local English one among others, late); the real AudioContext's gain read over time in every ending |
| 3 where directions start | each control's exact `NAV_GO`; absent before a `nav`; the question and its button; C19 for ok, a refusal, no answer |
| 4 route on the map | canvas pixels ahead / behind / the dashes / the marks; dark and light base; pan, zoom, resize; replaced routes; C18; on:false; pan times |
| 5 panel | the states' words, the steps, the next marked and in view over a whole drive, a press on a step, Stop, the chip, at 1500 and 360 px |
| 6 drive mode | the popover's rows per state and what they send; Pick by real touch (press, drag, pinch, Cancel, Esc, leaving); refusals in the strip; the turn card for 27 type / mod pairs and every state; rule C11 at 7 sizes Night and Day; Day contrast (text >= 7, icons / borders >= 3) |
| 7 nothing else moved | written and recorded on the untouched page first: the ten buttons' boxes, words, icons, tips at 7 sizes Night / Day, what they do, the readout, Layers, Esc, the wake lock, the map's menu, the marker panel, the pin |
| 8 hostile input | HTML in every text field shown as text and spoken as is; malformed `nav` / `nav_route` of every kind |
| 9 journey | from a fresh profile: right press -> Directions to here -> route + steps -> Drive -> the card counting, every say spoken once with the hand-written sentence -> Arrived; Drive -> Navigate -> To the transmitter |

Every test was seen failing once: on a real fault while it was written (the
arrival's spoken name, the panel's list losing its scroll, the voice stand-in
not installed), and on one mutant page per test (`mut/`).

## Round 2: against the real router and guidance (2026-12-20)

The page driven from nothing, by real clicks, against the merged receiver
(its router and guidance on New Zealand's and Fiji's road files) with a
stand-in gpsd moving the station along the router's own lines; every `nav`
message checked as it came: the card's arrow, distance, name, "then" and
line, the panel's marked step and its text, and each say spoken once in
C7's words (an independent copy of C6 / C7 in the tests, not the page's).

**Found and changed** (each with a check that fails on the page before it):
- "then" + the arrival in a spoken sentence said "..., then you have
  arrived at X. It is on the left." while still driving: now "..., then you
  arrive at X." (C7, an arrival not yet reached).
- The card's name line, the arrival next, read "You have arrived at X. It
  is on the left" from 130 m out: now "You arrive at X".
- OSM's `a;b` lists in `dest` / `ref` / `exit_ref` were shown and spoken
  raw ("Keep right toward Waitakere;Helensville"): now split (C7, lists
  from the map).
- The steps list had the browser's white scrollbar: now the sidebar's.
- Before the first route (`routing`, `no_position` at the start) the panel
  showed "10 m · 1 min" (the receiver's `left_m` 0): now nothing.
- The marked step slid out of the list's view when the list got lower
  under it (a state line on top, a lower window): now kept in view.
- Rule C25 (going the wrong way) built; a say of an unknown kind used to
  be dropped whole, so its `n` did not move the mark.

**Tests** (scratch, outputs carry the commit): j1 the short drive (the
journey from nothing: every way to give a destination, 2.3 km at real
speed), j2 the airport (27 km at 4x), j3 every state with stills (routing,
guiding, off route and the new route, arrived, no position and a fix again,
failed for each reason, the road file deleted while guiding, stopped from a
second tab), j4 says across four navigations, a second tab and a reload,
acks, j5 the Waiheke car ferry; t10 the lists, t11 the scrollbar (pixels,
light and dark base), t12 the arrival not yet reached and the empty
summary, t13 the marked step kept in view, t14 rule C25 (stills Day /
Night, phone, panel). Round 1's t1 - t9 pass on the final page after three
fixture corrections: the merged receiver sends its own `nav` / `nav_route`,
which the fixtures now hold back (round 1 had no receiver side); t6's card
for an arrival expects "You arrive at Depot"; t8's junk say of an unknown
kind has `n` 3 (was 99: its `n` now moves the mark). One mutant page per
new check, each caught (`out/mutants.txt`).

Measured on the drives: from the page load to guidance 3 clicks (the Map
tab, a right press on the map, "Directions to here"; the first route 9.6 s
after the load); the longest spoken sentence 16 words ("You have arrived.
It is on the right. The destination is 150 metres from the road."), the
longest with a distance 14 ("In 500 metres, at the roundabout, take the 3rd
exit onto Cyril Kay Road."). Read from ten other routes: a roundabout
followed within 150 m by another gives 21 words ("At the roundabout, take
the 1st exit onto Kimbolton Road, then at the roundabout, take the 3rd exit
onto Stafford Street.").

**Read from real routes** (eleven routes, the router's own steps; reported,
nothing changed on the page): unnamed short turns at the start and the end
(service roads, car parks), name-change `continue` steps and repeated
`keep ... onto <the same name>`, a start at sea snapped onto a ferry that
reads "Head south-west on ... Vehicular Ferry" without a ferry step, a
`turn` with only a `dest` says "Turn right" (C6 gives a turn no "toward").

## Not verified

- **A real phone, real voices and a real drive**: everything above ran in
  headless Chromium with a speech stand-in and a stand-in gpsd.
- **Real voices**: how the chosen voice sounds; Chrome on Android, Safari /
  iOS (speech needs a press there too: `navPrime` assumes one press is
  enough); speech with the screen locked or the browser in the background
  (the page stops speaking when hidden - by design, so nothing is cut off
  half-said later); whether a browser reports `end` after `cancel()`.
- **The ducking by ear**: the gain's values were read, not heard; a
  Bluetooth car kit's latency.
- **A real touch screen in a car**: a press on a bumpy road (the 8 px move
  limit), the strip's reach, gloves.
- **Rule C25 against a real receiver**: `back` and its say were tested on
  stand-in messages only (the receiver's side, rule G23, was not built yet).
- A light base map with real street tiles (no internet here: the light case
  was tested by marking tiles as drawn).
