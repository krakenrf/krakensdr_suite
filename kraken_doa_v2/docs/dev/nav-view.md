# The turned and tilted map in drive mode (part E)

Drive mode's map as a car navigator shows it: **North up** (the map as it
always was), **Heading up** (turned so that the vehicle's heading points up
the screen) and **Tilted** (heading up, the ground seen from behind and
above, the vehicle low on the screen). One round button on the map steps
through them. The rules are *navigation.md* section 13 (V1 - V23); this
file holds the design, the constants' reasons and the measurements. Page
only: the `DRIVE VIEW` section of `kraken_doa.html`, after `DRIVE MODE`.

## How it works

The page's map was written for a north-up, flat window: about a hundred
functions place things with `mapLatLonToScreen`, cull with `mapW` /
`mapH`, draw tiles on a north-up grid and put labels at screen points.
Part E leaves all of them as they are.

- **The plane.** In the turned views the map canvas (`#map-canvas`) still
  draws north up and flat - but on a *plane*: `mapW` x `mapH` are the
  plane's size and `mapState.mx / my` its middle, a box of ground that
  holds everything the view sees (and where the vehicle will be
  `DV_AHEAD_S` on, plus `DV_MARGIN` px). Every function of the map draws
  on it unchanged.
- **The camera.** One CSS `matrix3d` on the canvas (origin `0 0`) puts the
  plane on the screen: the homography of a perspective camera, MapLibre's
  own model - the screen's middle looks at the camera's centre, a
  vertical field of view of `getVerticalFieldOfView()` (36.87 degrees),
  one world pixel per screen pixel at the centre, the bearing clockwise
  from north, the pitch from straight down. The centre is placed so that
  the vehicle stands at the anchor: the free part's horizontal middle,
  `NAV_VIEW_ANCHOR` of the way down it (`dvProjAt`).
- **The base map.** A vector base map turns and tilts by itself: each
  frame it gets the camera with `jumpTo({center, zoom, bearing, pitch})`
  (`dvMl`, called by `vecFrame` / `vtoFrame` and by each moving frame) at
  the pane's size and the device's pixel ratio - so its names stay upright
  and sharp. When it is the base map, the canvas's homography is fitted
  to where `project()` puts four ground points of the free part
  (`dvHFit`), so the page's drawing and the base map agree by
  construction; the model alone agrees with MapLibre to 1e-8 px (test 1),
  the fit is the guard against a future MapLibre. Picture tiles are drawn
  on the plane like the rest: their names turn with them (rule V9 allows
  it; said here and nowhere on the page).
- **Text.** While turned, `mapCtx.fillText` / `strokeText` are own
  properties of the context that record each call (its text, its box's
  middle on the plane from the context's transform, its font and styles)
  instead of drawing; `dvLabDraw` draws them level on a canvas of the
  screen's size (`.dv-lab`) at their projected places every frame. In
  Tilted a label is scaled by the ground's scale at its place (never
  above 1) and left out under `DV_LAB_MIN` (9) px. From `dvDrawStart` to
  just after `offDraw` the recording is muted: the graticule's edge labels
  are not drawn while turned (rule V14; the offline areas' labels are not
  drawn in drive mode at all). Labels over the attribution are left out.
- **Input.** While turned, capture-phase listeners on `#map-pane` give
  each pointer event on the canvas `offsetX / offsetY` on the plane (the
  inverse of the camera), so the map's own handlers work unchanged: a
  press for Pick on the map takes the place under the finger (test 2:
  worst 0.004 px). During a gesture its moves use the camera of the
  gesture's start, so a finger held still stays still while the camera
  moves on, and a pinch's distance is measured in one frame. A drag turns
  Follow off (`dvDragOff`), back to North up about the place in the free
  part's middle; a zoom (+ / -, wheel, pinch, double-click: `mapZoomAt`)
  zooms about the vehicle, the plane keeping the vehicle where it was on
  it. (Chromium already gives `offsetX / offsetY` through a `matrix3d`
  correctly - 0.004 px from the page's own, test 2; the page's are kept
  for the gesture's frozen camera and for browsers that don't.)
- **Frames.** Between ticks only the camera moves: `dvFrame` steps the
  camera (`dvStep`), sets the vector map's camera and the canvas's
  matrix, and draws the labels. The plane is drawn again only when the
  view leaves it (`dvCovered`), at a zoom, a resize, a view change - or
  when the page's data changes (its own `mapDraw`). Someone else moving
  the map (a fit, the replay's Follow) is caught at the start of the
  next draw (`dvDrawStart`: the plane again around the camera).
- **Pixels.** The plane's pixel ratio is lowered so that the plane and
  the labels' canvas hold at most `NAV_VIEW_MAX_MP` megapixels together
  (the labels' canvas at most ratio 2, 1 if need be); MapLibre's canvas
  keeps the device's ratio. A change of the device's ratio plans the
  plane again at the next `mapResize`.
- **Leaving.** North up again (a press, Follow off, Whole route, leaving
  drive mode): the context's own `fillText` back (the own properties
  deleted), the listeners and the two extra elements removed, the
  canvas's inline transform and size cleared, both vector maps back to
  bearing 0, pitch 0 and a pitch limit of 0, their camera keys cleared so
  their next frame sets the view as before; then `mapResize` as always.

### Two numerical traps (found by test 1)

- **CSS keeps 7 decimals of a number.** The browser parses a
  `matrix3d` with about seven decimals, too few for the perspective
  entries (about 1e-4): on a 1500 x 900 window the canvas stood 1.35 px
  off. The matrix is scaled so that its largest perspective entry is
  about 1 (a homogeneous matrix means the same at any scale): 0.0003 px.
- **The fit's linear system** in plane coordinates of thousands of px is
  ill-conditioned: `dvHomog` solves it on the points moved to their
  middle and scaled to about 1, then undoes that.

## Constants (rule V21)

| Constant | Value | Why (set by looking at the result) |
|---|---|---|
| `NAV_VIEW_PITCH_DEG` | 50 | about 1.8 screen heights of road ahead on an upright phone; the far names still read; at 60 the far end is a smear of tiny names, at 40 it looks like a flat map leaning |
| `NAV_VIEW_ANCHOR` | 0.72 | twice as much road ahead as behind; lower, the vehicle meets the buttons' row on a phone |
| `NAV_VIEW_SKY` | 0.12 | the far end fades into the HUD's background colour (its `--s1`, Day or Night) over this part of the free part: no hard far edge |
| `NAV_VIEW_TURN_DPS` | 120 | a right-angle corner in about 0.75 s: follows the corner without a whip |
| `NAV_VIEW_EASE_MS` | 400 | under the 500 ms between ticks: a tick is met before the next one comes |
| `NAV_VIEW_DR_MAX_S` | 1.5 | a 1 Hz GPS never stalls the picture; a stop costs 1.5 s of moving on |
| `NAV_VIEW_MAX_MP` | 4 | the page's map canvases in the turned views; iOS refuses canvases over about 16.7 MP in all |
| `NAV_VIEW_ZOOM` | 16 | rule V23: streets a block or two ahead |
| `NAV_VIEW_ZOOM_MIN` | 15 | below it the town, then the country, leans back |

The part's own: `DV_JUMP_M` 50 (V7), `DV_OFF_M` 40 (V6), `DV_FOV` 36.87
(until the map says), `DV_MAXPITCH` 60 (MapLibre's limit while Tilted;
0 otherwise, as made), `DV_MARGIN` 48 px, `DV_AHEAD_S` 2 s, `DV_LAB_MIN`
9 px, `DV_V_MIN` 0.5 m/s (slower is standing), `DV_PLANE_MAX` 6144 px,
`DV_CAP_ON` / `DV_CAP_OFF` 14 / 8 ms (the frame cap's moving average).

## The rules, as built

- **V1** drive mode only: `dvS` is null outside it; no listener, timer,
  transform or extra canvas then (test 3 checks the pane after leaving).
- **V2** the button `#dv-view`: the free part's bottom left corner, 12 px
  in (the other corners hold the offline notice / the strip, Navigate and
  Voice); `--dv-b` in size. Its picture: North up - the needle alone;
  Heading up - the needle on a dial with the heading's mark at its top;
  Tilted - the same dial foreshortened. The needle's north half is
  filled, the south half hollow; it points to north on the screen
  (`rotate(-bearing)`).
- **V3** `kraken_drive_view` = `{"nav": <view>, "free": <view>}`;
  defaults Tilted / North up. A press steps the view shown and stores it
  as the present situation's choice; a turned choice turns Follow on.
- **V4** a turned view needs Follow and a position once (a gap in the
  position keeps the view, standing).
- **V5** the vehicle: `#dv-veh`, a 44 px arrow in the HUD at the anchor;
  the map's mast and callsign (`mapRings`) and the heading tick
  (`rdfDraw`) are not drawn while turned.
- **V6** `nav.pos` while directions are on and `off_m` <= 40; else the
  station's position and heading as Follow uses them; no heading: the
  last one of this drive-mode session, none ever: north up. Going the
  wrong way (`navBack(nav)`, rule G23): the place stays `nav.pos`, the
  heading is the station's own (`dvStHdg`; none: the route's direction
  turned round), so the road driven down runs up the screen and the
  route lies behind the vehicle. The turn when `back` comes or goes is
  an ordinary V7 tick: the short way round at `NAV_VIEW_TURN_DPS`, the
  place unmoved. (Before 2026-12-21 the route's direction was kept, and
  the map showed the vehicle going the right way under "Make a U-turn".)
- **V7** a tick: a change of the source's position or heading (polled
  every 250 ms by drive mode's tick). The speed is the GPS's
  (`rdfStatus.station.spd`), else from the last two ticks. Between ticks
  the camera moves on along the heading for at most `NAV_VIEW_DR_MAX_S`;
  a new tick is met by easing the difference out over `NAV_VIEW_EASE_MS`
  (smoothstep); over 50 m away it is met at once. The heading alone never
  jumps: the bearing turns the short way at min(`NAV_VIEW_TURN_DPS`, the
  difference / 0.4 s). The frame loop runs only while something moves;
  a frame whose moving average costs over 14 ms caps the loop at every
  other display frame (off again under 8 ms). Reduced motion: no
  moving on, no easing, no turning - the picture steps to each tick.
- **V8 - V9, V11 - V14**: see "How it works" and the tests.
- **V10** vector sets, the online vector map, picture tiles and no base
  map: the vector maps through `dvMl`; the rest is drawn on the plane.
- **V14** the attribution is part of the pane, upright, never under a
  label; the page has no scale bar (nothing to hide in Tilted).
- **V15** the transmitter fit while turned and without directions
  (`dvFitTx`): out to whole zooms until the estimate is 60 px inside the
  free part below the faded far end. With directions on it does not run.
- **V16** a resize or the device turned over replans (`dvResize`); Day /
  Night changes the fade's colour; another base map gets the camera at
  its first frame; a lost vector map leaves the model's homography; the
  page hidden stops the frames (the next one goes on from the real
  time); directions starting or ending set the situation's view.
- **V17** MapLibre calls added: `jumpTo` with `bearing` / `pitch`,
  `setMaxPitch` (60 while Tilted, 0 on leaving), `getMaxPitch`,
  `getVerticalFieldOfView` and `project` (reading the camera),
  `setPixelRatio` / `resize` at the pane's size. The map stays
  non-interactive; the vendored file is unchanged.
- **V23** a turned view that begins with directions on below zoom 15 is
  set to 16 (`dvSync`); the user's zoom after that is kept.

## Hooks outside the section (each marked `DRIVE VIEW`)

The globals block (`let dvS`), `mapZoomAt`, the pan branch of `mapInit`'s
pointermove, `mapResize`, `mapRings`, `mapDrawNow` (start, after
`offDraw`, end), `rdfDraw` (the lobe's size, the heading tick),
`v2tLobeDraw`, `bhMapDraw`, `lrDraw` (the lobe's size: the window's, not
the plane's), `vecFrame`, `vtoFrame`, `driveSync`, `driveFollowTick`,
`driveEnter`, `driveLeave`; CSS beside the drive HUD's (and `.dv-in` kept
by drive mode's rule that hides the pane's other children); the button
and the arrow in the HUD's markup; the `compass` and `dial` pictograms.

## Tests (2026-12-20, `tmp/nav/e/t`, commit 0aa95584)

Headless Chromium with a software GPU on the development machine, against
a TEST receiver with the Auckland vector fixture (`osm.shortbread`, z0 -
14) and a picture set made for the test. Each test was seen failing once
with a mutant of the code (`mut.py`, one or more per test).

| Test | What | Result | Mutant that made it fail |
|---|---|---|---|
| t1_v8 | 1,000 places x 12 bearings x 7 sizes x Heading up / Tilted x 9 points: the page's place vs `project()`; the route's pixels on MapLibre's places | 18 / 18; worst 0.0003 px (1500 x 900), the model alone 0.0000 px; route 43 / 43 and 50 / 50 points | the field of view 40 degrees (4 - 20 px); the canvas turned about its middle (0 of 79 points) |
| t2_pick | 200 real presses for Pick on the map, turned | 14 / 14; worst 0.0042 px | the offset 3 px off |
| t3_v12 | North up and after leaving (from each view): the page's canvas and the vector map's camera vs the build before, the screenshots (none / picture tiles), computed styles, listeners, a drag and a wheel | 78 / 78 | the pitch limit left at 60; a half-pixel shift in North up (40 failures) |
| t4_v11 | every 5 degrees x 7 sizes x 2 views x 3 base maps: the plane covers the free part; no background pixel | 5 / 5 (3,024 cases, 2,016 screenshots) | no margin, no far end |
| t5_v9 | every `fillText` / `strokeText` | 19 / 19 | the text not caught (8 failures) |
| t6_journey | presses from a fresh profile: V3 / V4 / V6 / V15 / V16 / V23 | 45 / 45 | both choices stored at once; the station's heading with directions; no street zoom |
| t7_drive | a real road (NZ road file, 2.1 km, a right angle, a roundabout) at 50 km/h, every frame; reduced motion | 11 / 11; fastest 38.9 m/s (easing), turning at most 120.0 deg/s, a 148 degree swing within 1.5 s, no frame while standing | every tick met at once; frames while standing |
| t8_cost | frame times, redraws, megapixels at ratios 1 - 3, CPU 4x / 6x | 32 / 32 | the plane drawn at every frame; the pixel limit 40 MP |
| t8 (30 min) | the replayed drive for 1,800 s, the heap every 30 s | 2 / 2; the heap's floor per 5 minutes 41.6, 44.5, 43.1, 41.8, 44.0 MB | - |
| t9_misc | the layout with the button, contrast, the needle from pixels, the attribution, the words, the palette check | 120 / 120 | the needle not turned; labels over the attribution |

Measurements (t8, moving Tilted view, the 100,000-point route and the heat
map, the vector base map):

| Size | Frames in 20 s | Script time per frame, median / worst | Part E's own | MapLibre's redraw | Plane redraws (frame loop) |
|---|---|---|---|---|---|
| 400 x 800 | 402 | 6.6 / 16.8 ms | 0.6 / 3.3 ms | 5.9 / 15.9 ms | 15 |
| 360 x 640 | 504 | 5.7 / 17.6 ms | 0.6 / 3.2 ms | 5.1 / 16.6 ms | 8 |
| 800 x 400 | 422 | 5.9 / 18.4 ms | 0.6 / 6.9 ms | 5.3 / 17.3 ms | 26 |
| 740 x 360 | 364 | 7.1 / 24.2 ms | 0.7 / 6.5 ms | 6.1 / 23.6 ms | 26 |
| 400 x 800 ratio 3, CPU 4x | 57 | 27.0 / 139 ms | 2.8 / 28.5 ms | 23.4 ms | - |
| 400 x 800 ratio 3, CPU 6x | 55 | 34.8 / 176 ms | 4.4 / 38.0 ms | 30.1 ms | - |

The page's map canvases at ratio 3: 3.96 - 3.99 MP (the plane at ratio
1.3 - 2.7); MapLibre's at the device's ratio (2.1 - 2.9 MP). With CPU
throttling the frame cap turns on; the view then moves at about 3 frames
a second in this browser (a software GPU) - see "Not verified".

## Not verified

- A real phone (the frame times are headless Chromium with a software
  GPU on the development machine) and Safari. Under 4x / 6x CPU
  throttling the moving Tilted view ran at about 3 frames a second here:
  a frame's own script time was 27 / 35 ms (median; MapLibre's redraw
  23 / 30 ms of it), the rest of the time between frames went to the
  page's other work, not broken down. Whether a slow phone with a real
  GPU does better is open.
- A pinch while the camera moves (the gesture's frozen camera): no test.
- The online vector map (`vto`) with a live server: only its code path
  through `dvMl` (the same as the vector sets').
