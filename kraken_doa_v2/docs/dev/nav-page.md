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
  `aria-busy`, a spinner), then the `ack` with its `req`: ok closes the map
  popup that held the control - the map's menu, the search pin's popup
  (`mapSel = null`; the pin stays), that marker's panel (`mkClose`, only if
  it is still the one open) - so it does not cover the Directions panel;
  the DF box and drive mode are unchanged. A refusal's sentence shows
  under that control, which stays open (the strip in drive mode). No
  answer in 10 s: "No answer from the receiver". The receiver refuses a
  point only for bad input: a destination it cannot reach is answered ok,
  then told by `why` in the panel (the popup has closed by then).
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

## After round 3: the question's button closes the popup

Found by the final journey at 400x800 (road data added through the panel,
then Directions, then the drive, in one page session): after "Directions
need road data." -> **Open Offline maps** the search pin's popup stayed
open over the panel and hid its Road data part. `navHolderClose(src)` now
closes the popup that held the control there too (the same three cases as
on an ok answer: the map's menu, the pin's popup, that marker's panel).

The same journey with the Offline maps panel left open: on a phone's map
(a pane 446 px high, the column 60 % of it) the two panels shared the
column in proportion and the steps list was left 1 px of its 237.
`navPanelFloor()` gives the panel a least height - its top part and two
steps, measured when the top's text or the list changes - so the other
panel shrinks first (to its heading there); `.map-nav` alone could be
squeezed like that because its top part does not shrink and only its
list scrolls.

## Round 3: the wording after real drives, directions with the tilted map (2026-12-20)

**The five wording rules** (contract at 1bcdc458, rules C6 / C7), one table
still: `NAV_SENT` takes the step formatted (`navFmt`) and a context `o` with
three more fields - `prev` (the step before it in `nav_route.steps`:
`navPrev(i)`), `bare` (a "then" part) and `list` (the steps list):
- **A large roundabout**: `exit_n` above `NAV_EXIT_N_MAX` (6) with a name, a
  ref or a dest: "At the roundabout, take the exit onto `<road>`" (only a
  dest: "... take the exit toward `<dest>`"); the card's name line is the
  road (or "toward `<dest>`"), not "9th exit". Without any of the three the
  number stays.
- **A turn toward a place**: a `turn` without a road but with a `dest`:
  "Turn right toward Hamilton" (Bear / Turn sharp alike), in the list, the
  voice and the card (the card already showed "toward ...").
- **The same road**: `navSame` compares the road (`name`, else `ref`) of the
  step and of the step before it as shown (or, for the voice, as spoken - a
  ref list's first part); equal: "to stay on `<road>`" in place of "onto
  `<road>`". The card's name line then reads "Stay on Cobham Drive" (a
  roundabout's "2nd exit · stay on Fenton Street"). The step before is the
  route's, never `nav.road`; a step whose predecessor the page has not got
  (a `next` before its route) reads "onto". "toward" still wins over it for
  a `keep` / `exit` with a dest.
- **The steps list's arrival**: "Arrive{ at `<name>`}{, on the left}" (no
  end-gap sentence there); the arrive say keeps "You have arrived ...".
- **A short then part**: the then step's sentence with `bare` - no "onto",
  "to stay on" or "toward" ("..., then keep right.", "..., then take exit
  8B.", "..., then at the roundabout, take the 3rd exit."); the arrival
  keeps its name ("..., then you arrive at Depot.").

Choices where the contract is silent: the card's "Stay on" (C6 names the
voice, the card and the list for the same-road wording; the card shows the
road, so it says "Stay on <road>"); a large roundabout with only a dest says
"toward"; in a `then` part a large roundabout is "at the roundabout, take
the exit" (no number, no road).

**Directions and the turned / tilted map together**, first run on the
merged tree (receiver built from 7772381f, the page of this branch, New
Zealand's road file, the Auckland vector map fixture, the stand-in gpsd):
journeys from a fresh profile by real presses (taps on the phone sizes) -
the search (typed coordinates), the pin's Directions, the rail's Drive (on a
phone through the menu's drawer). Found, with stills (`tmp/nav/c3/shots`):
nothing in this part's code. What was read and how it reads:
- Drive mode with directions starts Tilted at zoom 15.8 (the search's own
  zoom, already street level - rule V23 leaves it); the route runs up the
  screen from the vehicle within 1 - 12 degrees away from a step; the
  vehicle's arrow stands on the route within 3 px; the card, the readout,
  the view button, the vehicle and the twelve buttons do not overlap at 400
  x 800, 360 x 640, 800 x 400 and 1400 x 900; the attribution is in the
  window with nothing over it.
- At every change of the next step, stills in Tilted, North up and Heading
  up (three presses of the view button): the card's distance and name are
  the receiver's next step; in the turned views that step's point is above
  the vehicle; the turn's sense on the screen (in, out) is the card's arrow's
  (no view mirrors it); the voice's last sentence is about that step or the
  one just passed. At 4x speed (56 m/s) right after a sharp turn the
  camera is still turning (rule V7: 120 degrees a second) and the next step
  can stand beside the vehicle for a second - not checked while turning.
- Off the route and back; the arrival ("Arrived" and the place on the card
  over the tilted map); the directions' own end 20 s later (the card goes,
  the view becomes the free choice, North up, no transform); a Stop from
  another tab (the same); Whole route (North up, Follow off, the whole route
  inside the free part) and Follow again (Tilted, street zoom); Day / Night
  over the tilted map; the Directions panel outside drive mode (North up,
  flat, no part E state) and a press on a step.
- **Going the wrong way** (rule G23, receiver 7772381f): driven off against
  the route from a standing start at 8 m/s, `back` came after 1.4 s; the
  card shows the U-turn and "Make a U-turn"; "Make a U-turn when you can."
  was spoken once; turned round, the card is the next step again at once.
  As first built, Tilted kept the route's direction (rule V6, within 40 m):
  the route ran **up** the screen while the vehicle moved down it, so "Make
  a U-turn" sat over a map that showed the vehicle going the right way.
  Rule V6 now takes the station's own heading while `navBack(nav)` (`dvSrc`;
  no heading: the route's turned round). Driven 250 m along the route and
  then back down it at 6 m/s (receiver at 8bb73325, fixes at 2 Hz): `back`
  after 1.3 - 1.4 s; in Tilted and Heading up the camera is the car's track
  (0 degrees off), the route straight below the arrow (170 - 179 degrees
  from up), the road ahead above it, the arrow 0.3 px from the road; North
  up unchanged. Turned round: `back` gone after 0.8 s, the camera back on
  the route's direction; both turns within V7, no jump of the place (k3,
  400 x 800 and 800 x 400; the old `dvSrc` fails these checks).
- **A missed turn**: until the vehicle is 40 m off, the tilted map keeps the
  route's direction after the turn (the vehicle moves sideways on the
  screen), then the station's track, then the new route's - each turned at
  up to 125 degrees a second over 0.4 s (the sampling's jitter; rule V7's
  120), no jump. The new route's first step (a turn 45 m on) was said at
  once.
- **A route that begins away from the vehicle** (parked in the Auckland
  Domain, 171 m from the route's first point): `guiding`, `off_m` 172, the
  view at the station with its own heading (rule V6); the route drawn
  away from the vehicle with nothing joining them, the card "100 m · Domain
  Drive" - the distance of the route from its first point, not from the
  vehicle. Reported, not changed (no rule asks for a join; proposed).

Measured on the drives (the sentence files `out/sentences_*.txt`): the
longest spoken sentence 16 words, the arrival with an end gap ("You have
arrived. It is on the left. The destination is 100 metres from the road.");
the longest with a distance 10 ("In 500 metres, keep right onto George Bolt
Memorial Drive."); the longest with a then part 10 ("Turn left to stay on
Albert Street, then turn left."). On fourteen real routes (r7, the page's own
functions): 18 words, two roundabouts 160 m apart ("At the roundabout, take
the 1st exit onto Kimbolton Road, then at the roundabout, take the 3rd
exit."); a near say with "to stay on" a long name 17. Met there: one large
roundabout (the Basin Reserve, `exit_n` 7), two turns toward a place, 21
steps "to stay on" (mostly roundabouts and keeps on a state highway), 36
short then parts.

Seen on the merged page, not this part's: with no position at all yet
(`routing`, `no_position` at the start) drive mode stays North up (part E's
`dvSync` needs a fix); leaving drive mode closes the search pin's popup (a
press on the pin opens it again); `dvS.tb` follows `nav.pos.hdg` up to
0.3 s late after a turn.

**Tests** (scratch `tmp/nav/c3`, outputs carry the commit): t20 the five rules
(80 checks: the list, the card, the voice's now and near, hand-written from
the contract; it fails on 1bcdc458's page), r7 the page's own sentences for
fourteen real routes, k1 the journey at four sizes and the airport at 4x,
k2 the two tabs, k3 the wrong way, a missed turn and a start away from the
road; round 2's j1 - j5 / t10 - t14 and round 1's t1 - t9 and part E's t1 - t9
again on the merged page. One mutant page per new check (`mutants3.py`).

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
- **Rule C25 against a real receiver**: one drive (round 3, k3) with the
  receiver of 7772381f and a stand-in gpsd: a start driven off the other
  way and turned round; a new route that begins behind the vehicle was not
  met (the router's route there went on ahead).
- A light base map with real street tiles (no internet here: the light case
  was tested by marking tiles as drawn).
