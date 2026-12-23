# The turned and tilted map in drive mode (part E)

Drive mode's map as a car navigator shows it: **North up** (the map as it
always was), **Heading up** (turned so that the vehicle's heading points up
the screen) and **Tilted** (heading up, the ground seen from behind and
above, the vehicle low on the screen). Since round 2 (2026-12-21) turn and
tilt are two choices with a round button each - the compass (North up /
Heading up) and the tilt button (Top down / Tilted) - so all four pairs
exist, and a drag only turns Follow off: the view stays turned and tilted
and the vehicle's arrow moves on over the map (see "Round 2: turn and tilt
apart" below). The rules are *navigation.md* section 13 (V1 - V32); this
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
  a ground point (`dvS.cam`) stands at the free part's horizontal middle,
  `dvS.anc` of the way down it (`dvProjAt`): with Follow on that point is
  the vehicle and `anc` is `NAV_VIEW_ANCHOR` (heading up) or 0.5 (north up
  and tilted); with Follow off it is the ground at the free part's middle
  (`anc` 0.5) and stands.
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
- **Text and line work.** While turned, `mapCtx.fillText` / `strokeText`
  are own properties of the context that record each call (its text, its
  box's middle on the plane from the context's transform, its font and
  styles) instead of drawing; so are the path calls, `stroke` and `fill`
  (round 2, rule V32: see "Round 2: sharp line work"). `dvLabDraw` draws
  what was recorded, in the order it was drawn, on a canvas of the
  screen's size at the device's pixel ratio (`.dv-lab`) every frame: the
  text level at its projected place, the line work through the camera. In
  Tilted a label is scaled by the ground's scale at its place (never
  above 1) and left out under `DV_LAB_MIN` (9) px. From `dvDrawStart` to
  just after `offDraw` the recording is muted: the graticule's edge labels
  are not drawn while turned (rule V14; the offline areas' labels are not
  drawn in drive mode at all), the base map's own drawing stays on the
  plane. Labels over the attribution are left out.
- **Input.** While turned, capture-phase listeners on `#map-pane` give
  each pointer event on the canvas `offsetX / offsetY` on the plane (the
  inverse of the camera), so the map's own handlers work unchanged: a
  press for Pick on the map takes the place under the finger (test 2:
  worst 0.004 px). During a gesture its moves use the camera of the
  gesture's start, so a finger held still stays still while the camera
  moves on, and a pinch's distance is measured in one frame. A drag turns
  Follow off and moves the camera under the finger (`dvDragOff`); a zoom
  (+ / -, wheel, pinch, double-click: `mapZoomAt` -> `dvZoomAt`) zooms
  about the vehicle with Follow on, about the pointer with Follow off
  (round 2). (Chromium already gives `offsetX / offsetY` through a `matrix3d`
  correctly - 0.004 px from the page's own, test 2; the page's are kept
  for the gesture's frozen camera and for browsers that don't.)
- **Frames.** Between ticks only the camera and the vehicle move: `dvFrame`
  steps them (`dvStep`). When the camera moved (a tick, a drag, a zoom),
  it sets the vector map's camera and the canvas's matrix and draws the
  sharp canvas again (text and line work); when only the vehicle moved
  (Follow off), only its arrow moves. The plane is drawn again only when the
  view leaves it (`dvCovered`), at a zoom, a resize, a view change - or
  when the page's data changes (its own `mapDraw`). Someone else moving
  the map (a fit, the replay's Follow) is caught at the start of the
  next draw (`dvDrawStart`: the plane again around the camera).
- **Pixels.** The sharp canvas gets the device's pixel ratio (up to
  `DV_SHARP_MP` x `NAV_VIEW_MAX_MP` = 3 MP; a bigger screen: the ratio
  that fits); the plane's ratio is lowered so that the two hold at most
  `NAV_VIEW_MAX_MP` megapixels together (the plane at least ratio 0.25;
  if that is still too much, the sharp canvas's ratio is lowered too).
  MapLibre's canvas keeps the device's ratio. A change of the device's
  ratio plans the plane again at the next `mapResize`. (Before round 2 the
  labels' canvas had at most ratio 2 and the plane the rest.)
- **Leaving.** North up and top down again (the buttons, Whole route,
  leaving drive mode; no longer Follow off): the context's own `fillText`
  and path methods back (the own properties deleted), the listeners and
  the two extra elements removed, the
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

## Round 2: sharp line work (rule V32, 2026-12-21)

In round 1 the page's line work (the route, the range rings, the DF
lobes, bearing lines, the estimate's ellipse) was drawn on the plane and
put on the screen by the `matrix3d`: the plane at a lowered ratio (1.8 at
400 x 800 ratio 3 in Heading up, 2.1 in Tilted; 0.45 on a 1920 x 1080
window), then magnified by the camera (up to about 1.5 near the vehicle)
and resampled by the browser. An edge that North up draws 1.5 device px
wide (10 - 90 %) stood 3.4 - 4.8 px wide in the turned views on a phone,
2 - 3.3 px on a desktop window: soft.

**Record and replay.** While turned, `dvHook` gives `mapCtx` own
properties for the path calls (`beginPath`, `moveTo`, `lineTo`,
`closePath`, `arc`, `ellipse`, `rect`, the two curves, `arcTo`,
`roundRect`), `stroke`, `fill`, `fillRect` / `strokeRect`, `clip`,
`save` / `restore`, the transform calls and the image calls (`DV_HOOK`);
each passes the call on to the plane's context as before. From the end of `offDraw` to the end of the draw (`dvMute(false)`
to `dvDrawEnd`) a path is also recorded in plane CSS px (through the
context's transform; arcs and ellipses flattened in their own space to
0.1 px at twice the plane's scale, curves on the plane), and a `stroke` /
`fill` in a plain colour is recorded as an op (the path, the colour, the
global alpha, the width, caps, joins, miter limit, the context's dash) *instead of*
drawn on the plane. Text and ops are one list, `dvS.ops`, in the order
the page drew them. `dvLabDraw` replays it on the sharp canvas every
frame (`.dv-lab`, the screen's size at the device's ratio):

- a stroke: dashes split on the plane (so they shrink with distance as
  the line does); each subpath cut at the near plane (`DV_W_MIN`: where
  the homography's w is 0.15 of the centre's, far below the screen),
  projected, segments off the screen (64 px margin) left out, points
  within half a pixel of the last one kept left out; the same path
  stroked again (a casing, then the line) takes the runs of the time
  before;
- Heading up (no pitch): the canvas's own stroke at the line's width x
  the plane's scale (the same everywhere), at least 1 CSS px;
- Tilted: the width follows the ground's scale across the line at each
  point (narrower with distance, as the base map's roads), at least
  1 CSS px (`min(1, width)`: a thinner line keeps its own width):
  - a thin line (`DV_THIN` 2 px or less on the ground) and an opaque one
    (the route, its casing in plain colour): the canvas's own stroke in
    pieces of one width class (4 % steps thin, 2 % opaque; a class
    changes only past three quarters of a step), pieces of one class one
    stroke; an opaque piece begins one point back (its join is its own:
    the overlap is the same colour);
  - a translucent wide line (the route's casing at 0.45 - 0.7): its
    outline built on the ground (strips through bends up to `DV_BEND`
    20 degrees, the join at sharper ones and where a strip would fold,
    the caps; the half width enlarged where the screen would show less
    than 1 CSS px) and filled once with the nonzero rule, so the pieces
    are one area and overlaps show no darker spots;
- a fill: each subpath cut at the near plane (Sutherland-Hodgman on w),
  projected, filled with its own rule.

**Contract (accepted 2026-12-21, rule V32's wording).** A translucent
wide line is drawn as one filled outline on the ground (one coverage:
no darker joins or overlaps); a line is never thinner on the screen than
`min(1, its width)` CSS px (a hairline floor: a line drawn thinner than
1 px keeps its own width).

A filled outline of a line about 1 px wide shows up to a fifth too faint
in Chromium (the rasterizer's coverage of a thin polygon), the canvas's
stroke does not: hence the stroke for thin lines. Chromium's `closePath`
cost as much as the rest of the outline (the 100,000-point route: 47 % of
the replay in a profile); the outline's pieces are left open (a fill
closes them).

**What stays on the plane, and why.** Everything drawn before
`dvMute(false)` (the base map's tiles, picture tiles, the graticule) and,
after it: images (`drawImage`, `putImageData`: the heat map
`rdfGridDraw`, the viewshed / signal map `plDrawSig`, the range layer
`rgDraw` - pictures of the ground, turned and tilted with it), gradients
and patterns, anything under a `clip`, a composite other than
source-over, a shadow or a filter, `Path2D` arguments, `arcTo` /
`roundRect` (their path), and the rest of a draw past `DV_REC_MAX`
(400,000) plane points. `dvS.n.pl` counts what
stayed in the last draw.

**Order.** Ops and text replay in the page's order, so line work over
line work (the ellipse over the route, a lobe over the rings) and text
over line work are as in North up (before round 2 all text lay on top).
The exceptions: what stays on the plane lies under everything replayed.
Where North up draws a picture over line work, the turned views show it
under: the heat map (`rdfDraw`'s start) over the route (`navDraw`) and
over `vsDraw` / `rgDraw`'s marks; `lrDraw`'s grid over the route and over
`rdfDraw`, `v2tLobeDraw` and `bhMapDraw`'s line work; `rgDraw`'s range
picture over `vsDraw`'s marks.

**Pixels.** The sharp canvas is at the device's ratio (`DV_SHARP_MP`:
up to 0.75 of `NAV_VIEW_MAX_MP`), the plane has the rest: at 400 x 800
ratio 3 the plane went from 2.7 MP (ratio 1.8 / 2.1) to 1.1 MP (ratio
1.16 / 1.38) - the base map's pictures under the line work are the
plane's.

**Hairlines frame to frame.** Tilted always takes the same way for a line
(no switch between ways as the camera moves), the width is a continuous
`max(width x scale, 1)` and the classes keep a quarter step of
hysteresis: a ring's width at one place changes from frame to frame by
no more than the canvas's own stroke changes as it moves by sub-pixel
steps (test t_flicker).

Measurements (headless Chromium, software GPU, the development machine,
shared with other runs: load 16 - 29; the edge tool `t/edge.py` over
stills, 10 - 90 % width in device px, the median per band):

| Size | View | Before (46ae1524): route / ring / lobe / ellipse | After: route / ring / lobe / ellipse | North up |
|---|---|---|---|---|
| 400 x 800 ratio 3 | Heading up | 3.81 / 3.84 / 4.17 / 3.46 | 1.57 / 1.53 / 1.58 / 1.45 | 1.53 / 1.49 / 1.65 / 1.34 |
| 400 x 800 ratio 3 | Tilted | 4.09 / 4.06 / 3.98 / 3.77 | 1.62 / 1.54 / 1.58 / 1.54 | 1.53 / 1.49 / 1.65 / 1.34 |
| 800 x 400 ratio 3 | Heading up | 3.50 / 3.72 / 3.99 / 4.02 | 1.52 / 1.52 / 1.56 / 1.47 | 1.60 / 1.53 / 1.65 / 1.49 |
| 800 x 400 ratio 3 | Tilted | 4.41 / 4.53 / 4.16 / 4.06 | 1.58 / 1.58 / 1.58 / 1.25 | 1.60 / 1.53 / 1.65 / 1.49 |
| 1400 x 900 ratio 1 | Heading up | 1.68 / 1.58 / 1.61 / 1.48 | 1.47 / 1.31 / 1.46 / 1.29 | 1.52 / 1.41 / 1.56 / 1.32 |
| 1400 x 900 ratio 1 | Tilted | 2.22 / 1.97 / 1.84 / 1.89 | 1.48 / 1.32 / 1.50 / 1.40 | 1.52 / 1.41 / 1.56 / 1.32 |
| 1920 x 1080 ratio 1 | Heading up | 2.46 / 2.09 / 2.04 / 1.91 | 1.49 / 1.29 / 1.45 / 1.29 | 1.51 / 1.40 / 1.55 / 1.36 |
| 1920 x 1080 ratio 1 | Tilted | 3.28 / 3.12 / 2.43 / 2.71 | 1.48 / 1.43 / 1.50 / 1.34 | 1.51 / 1.40 / 1.55 / 1.36 |

(The band nearest the vehicle; `tmp/nav/i2/out/s0_before.txt`,
`s0_after_4e3df13f.txt`, stills in `shots/s0_*`.)

Cost: t8 run on the round 2 page (`wip9`, the same as 4e3df13f) and, right
after, on the page before it (46ae1524), both under the same load (about
44): the moving Tilted view, the 100,000-point route, the heat map, the
vector base map, 20 s each.

| Size | Frames in 20 s, before / after | Script time per frame, median, before / after | Part E's own, median / worst, before / after | The sharp canvas's replay, median / worst |
|---|---|---|---|---|
| 400 x 800 | 52 / 73 | 24.7 / 24.7 ms | 3.6 / 18.5 - 4.0 / 19.1 ms | 2.7 / 13.2 ms |
| 360 x 640 | 96 / 88 | 20.1 / 21.8 ms | 1.5 / 8.0 - 3.9 / 33.4 ms | 2.1 / 16.1 ms |
| 800 x 400 | 80 / 72 | 19.1 / 24.2 ms | 1.4 / 16.5 - 4.8 / 38.6 ms | 2.8 / 14.9 ms |
| 740 x 360 | 83 / 87 | 17.7 / 21.8 ms | 1.6 / 16.9 - 4.2 / 22.1 ms | 2.5 / 11.5 ms |
| 400 x 800 ratio 3, CPU 4x | 24 / 27 | 45.0 / 47.4 ms | 4.6 - 11.8 ms | 7.4 / 25.5 ms |
| 400 x 800 ratio 3, CPU 6x | 17 / 14 | 38.4 / 52.4 ms | 7.4 - 24.7 ms | 14.4 / 52.9 ms |

The frames in 20 s are the machine's load, not the page (round 1's table
above had 364 - 504 on a quieter machine): before and after are within
each other's noise. Dearer: part E's own work per moving frame, by the
replay (2 - 3 ms here, mostly the stress route's 2,000 points on the
screen; 7 - 14 ms under 4x / 6x CPU throttling). Cheaper: the plane at
ratio 3 - 1.1 MP instead of 2.7 at 400 x 800 and at 800 x 400, 1.9
instead of 3.0 at 360 x 640, 1.6 instead of 2.9 at 740 x 360 - so every
plane redraw (the frame loop's and the data messages', 80 in 20 s here)
fills 35 - 60 % fewer pixels; the line work
and text are no longer drawn on it. Megapixels at ratio 3 (plane +
sharp canvas): 3.97 - 3.99 at the four sizes, MapLibre's 2.1 - 2.9 MP
beside. Raw: `tmp/nav/i2/out/t8_cost_g.txt`, `t8_cost_gbase.txt`.
Found on the way: Chromium's `closePath` was 47 % of the replay of the
stress route's outline (left out: a fill closes each piece).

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
Round 2: `DV_SHARP_MP` 0.75 (a 400 x 800 phone at ratio 3 fits whole),
`DV_REC_MAX` 400,000 points, `DV_W_MIN` 0.15, `DV_THIN` 2 px, `DV_BEND`
20 degrees (a miter of 1.5 %).

## The rules, as built

- **V1** drive mode only: `dvS` is null outside it; no listener, timer,
  transform or extra canvas then (test 3 checks the pane after leaving).
- **V2** (V25 since round 2) the compass `#dv-view`: the free part's
  bottom left corner, 12 px in (the other corners hold the offline
  notice / the strip, Navigate and Voice); `--dv-b` in size; the tilt
  button `#dv-tilt` 12 px right of it. The compass's picture: North up -
  the needle alone; Heading up - the needle on a dial with the heading's
  mark at its top (no longer foreshortened in Tilted: the tilt has its
  own button). The needle's north half is filled, the south half hollow;
  it points to north on the screen (`rotate(-bearing)`).
- **V3** (V26 since round 2) `kraken_drive_view` =
  `{"nav": {"up", "tilt"}, "free": {"up", "tilt"}}`; the older one word
  per situation is read as its pair.
- **V4** (V27 since round 2) a view on the camera needs a position once
  (a gap in the position keeps the view, standing); Follow is no longer
  needed.
- **V5** the vehicle: `#dv-veh`, a 44 px arrow in the HUD - at the anchor
  with Follow on, at its own place with Follow off (V28); the map's mast
  and callsign (`mapRings`) and the heading tick (`rdfDraw`) are not
  drawn while turned.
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
  time); directions starting or ending set the situation's pair.
- **V17** MapLibre calls added: `jumpTo` with `bearing` / `pitch`,
  `setMaxPitch` (60 while Tilted, 0 on leaving), `getMaxPitch`,
  `getVerticalFieldOfView` and `project` (reading the camera),
  `setPixelRatio` / `resize` at the pane's size. The map stays
  non-interactive; the vendored file is unchanged.
- **V23** a turned view that begins with directions on below zoom 15 is
  set to 16 (`dvSync`); the user's zoom after that is kept. Since round 2
  only with Follow on (choice (a) below).

## Hooks outside the section (each marked `DRIVE VIEW`)

The globals block (`let dvS`), `mapZoomAt`, the pan branch of `mapInit`'s
pointermove, `mapResize`, `mapRings`, `mapDrawNow` (start, after
`offDraw`, end), `rdfDraw` (the lobe's size, the heading tick),
`v2tLobeDraw`, `bhMapDraw`, `lrDraw` (the lobe's size: the window's, not
the plane's), `vecFrame`, `vtoFrame`, `driveSync`, `driveFollowTick`,
`driveEnter`, `driveLeave`; CSS beside the drive HUD's (and `.dv-in` kept
by drive mode's rule that hides the pane's other children); the two
buttons and the arrow in the HUD's markup; the `compass`, `dial` and
`tilt` pictograms; since round 2 also `navPopAct`'s Whole route (one call,
`dvWhole()`).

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

### Round 2 tests (2026-12-21, `tmp/nav/i2/t`, commit 4e3df13f)

The same set-up; the edge tool (`edge.py`: the profile across a line
every 0.05 px, the best channel, 10 - 90 % of the way from the line's
middle to its plateau) checked on drawn lines first (`edge_selftest.py`).
Each new test was seen failing with a mutant (`mut2.py`, `mutants.sh`).
The round 1 tests above were run again on the round 2 page and pass as
before (t1 with 200 places, t2, t3, t4, t5, t7), and t1 / t2 / t5 / t_sharp
also against a TEST receiver built from a1df3be5 (before round 2's
receiver changes). nav-c3's drive suites: k1 at 400 x 800 and 800 x 400
47 / 47; k3 (the wrong way) failed 2 - 6 of 25 checks on this page and 7 -
8 on the page before round 2 in the same hour (camera timing under a
load of 40 - 60), so it says nothing here either way.

| Test | What | Result | Mutant that made it fail |
|---|---|---|---|
| t_sharp | stills at 400 x 800 and 800 x 400 ratio 3, 1400 x 900 and 1920 x 1080 ratio 1, Heading up / Tilted: the route, a ring, the lobe's outline, a bearing line, the ellipse, near the vehicle / mid way / near the fade, each within 1.5 px of North up's; the canvases' megapixels; the sharp canvas at the device's ratio | 135 / 135 | the line work left on the plane (18 failures); the sharp canvas at ratio 1 on a ratio 3 screen (21) |
| t_place | the sharp route's line middle (from its pixels) against MapLibre's `project()`, 12 bearings x 7 sizes x 2 views, and 400 x 800 ratio 3 | 24 / 24; worst 0.85 px (740 x 360), 0.30 px at ratio 3 | the replay 3 px off |
| t_width | Tilted: the casing's width against 10 x the ground's scale across it (slope 1.03 - 1.15); the rings never thinner than the canvas's own 1 CSS px circle read the same way | 17 / 17 | a constant width; no floor; thin lines as filled outlines (the version before) |
| t_order | where the ellipse crosses the route the ellipse's colour on top, all three views, two sizes; the heat map's stills beside North up | 8 / 8 | the ops replayed in reverse |
| t_flicker | 80 frames of a moving camera: a ring's width at fixed places frame to frame and over the run, against the canvas's own circle moved by the same steps | 8 / 8 | the width snapped to whole device pixels |
| t3_v12 | (round 1's) plus: the context's own properties after leaving | 78 / 78 | the path hooks left on the context |
| t8 (10 min) | the replayed drive for 600 s, the heap after a collection every 30 s | 2 / 2; the floor 21.3 - 26.7 MB from the second minute on, 24.3 MB at the end | - |
| j_sharp | from a fresh profile by presses: the search, the pin's Directions, Drive, then stills along a short drive in Tilted / North up / Heading up (the view button), Day and Night, the vector set, picture tiles, no base map, the fixture's lobes at the vehicle; 400 x 800 ratio 3 and 1400 x 900 | 34 / 34 each; the route's edge in each turned view within 1.5 px of the same moment's North up | - (the stills looked at) |

### V24 - V32 together (the merged tree, 2026-12-21, `tmp/nav/i2`, merge f5472a9a)

nav-i1's model (two buttons, Follow off keeps the view, North up +
Tilted) and the sharp line work meet in `dvEnter`'s state (both sides'
fields), `dvOff` (both sides' resets) and `dvFrame` (nav-i1's three
branches: a frame that moved the camera - a tick, a drag, a zoom -
replays the sharp canvas through `dvApply` -> `dvShow`; a frame that
moved only the vehicle moves only its arrow). The replay reads no camera
field as the vehicle. Tests on the merged page:

| Test | What | Result | Mutant that made it fail |
|---|---|---|---|
| t_follow | North up + Tilted and Heading up + Top down against North up + Top down (edges, places); Follow off by a real drag (mouse at 1400 x 900, touch at 400 x 800 ratio 3) in Tilted, North up + Tilted and Heading up + Top down: each frame that moved the camera replayed through its own matrix, a still, edges and places with the finger held, places after it and after a wheel zoom; the vehicle moving with Follow off: no replay, the arrow at MapLibre's place of the vehicle, drawn over the sharp canvas | 96 / 96 | the replay skipped during a drag (9 failures); vehicle-only frames replayed (1); the sharp canvas over the arrow (1) |
| t3_v12 | leaving from each of the four pairs, Follow on and off (by a drag) | 116 / 116 | - |
| j_sharp | the four pairs by real presses of the two buttons | 46 / 46 at 400 x 800 ratio 3 and 1400 x 900 | - |
| the rest | t_sharp 135, t_place 24, t_width 17, t_order 8, t_flicker 8, t1 18, t2 14, t4 5, t5 19, t7 11, t8 32 | all pass | - |

Also on the merged page: nav-i1's suites (its kit on my ports) t1 25, t2 14,
t5 19, t6 45, t7 11, t8 32, n1 16, n2 23, n4 52, n9 189, k1 51 / 47, n3 11 /
11, n12 15 / 15 all pass; its t3 90 / 1 (the `pic_s2` scene it already
could not repeat); its t9 120 / 5 - the same five on nav-i1's own page
15c3c58c (the tooltip's old text, the needle in Tilted at headings 225 and
300), not from the merge; the older receiver (a1df3be5): old_rx 9 / 9, t1
18, t2 14, t5 19, t_sharp 35 at 400 x 800, all pass. k3 (wrong way, p400)
on a quieter machine (load 16 - 30): the page before the merge 0 and 0
failures of 25, the page before round 2 0 and 1; nav-c3's own k3 and k1
on the merged page fail 4 / 2 where they press the old one-button cycle;
nav-i1's adapted k3 2 of 25 (the route's place while turned back - as on
its own page).

The overlap exceptions as stills (`t_overlap.py`, no pass mark): the log
replay's heat map (`lrDraw`, alpha 0.8) lies over the route and the lobes
in North up and under them in the turned views - the route behind the
vehicle, faint under the heat in North up, shows plainly when turned; the
range layer's picture (`rgDraw`, alpha 0.75, its result stood in: no
terrain here) over a viewshed radius (`vsDraw`) in North up, under it
turned - the dashed ring a little brighter. A user switching views sees
the line work come up through the picture; nothing is lost from view.

## Round 2: turn and tilt apart (rules V24 - V31; 2026-12-21)

The user, after trying part E: a drag snapped the tilted map back to top
down; it should only turn Follow off, with a separate button for the tilt.
Rule V32 (sharp line work at any tilt) is built apart, in the drawing code.

### Design as built

- **State.** `dvS.up` ('north' / 'heading') and `dvS.tilt` (bool) are the
  pair shown; `dvS.view` is derived from them ('north', 'heading', 'tilt',
  'ntilt' for north up + tilted) for the tests' sake. `dvS.ch` holds the
  two situations' pairs as stored, `dvS.whole` Whole route's look,
  `dvS.fol` Follow as last seen by `dvSync`. North up + Top down is the
  untouched map (`dvOff`); the three other pairs run on the camera
  (`dvOn`), with pitch 0 or `NAV_VIEW_PITCH_DEG`.
- **The vehicle and the camera are apart.** `dvS.veh` `{x, y, b, lat}` is
  the vehicle as rule V7 eases it (`dvTick` takes each tick, `dvVehStep`
  moves it on between ticks: dead reckoning, easing, the bearing's turn).
  `dvS.cam` `{x, y, b}` is the ground point the camera places at
  `dvS.anc` of the way down the free part. With Follow on and `lock` set,
  `dvCamStep` puts `cam` on `veh` (the bearing `veh.b` in Heading up, 0
  in North up), the way back eased out by `coff` over `NAV_VIEW_EASE_MS`
  and the bearing turned at `cbr` (rule V7's rate). With Follow off
  `dvCamStep` does nothing: the camera stands.
- **Follow off** (`dvFree`, from `dvSync` when `driveFollow.on` turns
  false): `cam` becomes the ground point at the free part's middle with
  `anc` 0.5, the bearing kept, so the picture does not move; the buttons
  and + / - then work about that point.
- **Follow on** (`dvFollowGo`): the picture as it is is first re-anchored
  (its ground point at the new anchor, so nothing jumps), then the camera
  goes to the vehicle: at once over `DV_JUMP_M` away, with reduced motion,
  or when the pair changes at the same moment; else eased (`coff`, `cbr`).
  The anchor: `NAV_VIEW_ANCHOR` in Heading up, 0.5 in North up + Tilted
  (rule V31).
- **The drag** (`dvDragOff`, from the map's own pan branch): at its first
  move with Follow on the camera of the press is put back (the press's
  frozen gesture camera) and Follow is turned off. Its ground point is the
  press point's on the press camera - pressed above the faded far end
  (`dvSkyY`), as if pressed at the fade's lower edge, keeping the offset.
  Each move then translates `cam` by the difference between that ground
  point and the one under the finger now: a translation of the camera
  centre is exact for every screen point, so the ground point stays under
  the finger up to the browser's integer mouse coordinates.
- **Zooms** (`dvZoomAt`): with Follow on about the vehicle (the plane
  keeps `cam` where it was). With Follow off: a pinch about the ground
  point under the two fingers' middle at the pinch's start, kept under the
  fingers' middle as it moves (Chromium sends one finger's move at a time,
  so the middle of the moment alternates by a few px: measuring it per
  event drifted 2 px over a pinch); the wheel and a double-click about the
  pointer's ground point (`dvS.zq`, matched by its plane offsets); + / -
  about the free part's middle (`cam` itself).
- **The arrow** (`dvVeh`): `#dv-veh` at `dvGS(P, veh)` by an inline
  `translate() rotate()`, its turn the heading as the screen sees it (a
  1e-7 Mercator step along `veh.b` projected), hidden (`hidden`
  attribute) when its place is outside the free part or behind the
  camera. Written only when its key changes (`dvS.vk`).
- **Frames.** `dvFrame`: the plane drawn again only when the camera left
  it (`dvCovered`); the camera moved - `dvApply`; only the vehicle moved -
  `dvVeh` alone (no plane, no MapLibre camera). The frame loop runs while
  `dvStep` says something moves.
- **The buttons** (`dvPress` the compass, `dvTiltPress` the tilt;
  both `dvChoose`): the new pair is stored as the present situation's
  (rule V30, with Follow on or off), Whole route's look ends, `dvSync`
  shows it. `dvSet` keeps the ground point at the free part's middle
  where it was (the untouched map's point from `dvFlatG` when coming from
  North up + Top down), then with Follow on sends the camera to the
  vehicle at once.
- **The stored value** (`kraken_drive_view`): `dvChoices` reads
  `{"nav": {"up", "tilt"}, "free": {...}}`; a situation's old word
  ('north', 'heading', 'tilt' / 'tilted') is read as its pair (`DV_OLD`);
  anything else, or a broken value, is that situation's default
  (`DV_DEF`). A press writes the new form for both situations.

### Choices the contract left open (accepted 2026-12-21)

- **(a)** Rule V23's street zoom applies only with Follow on (a view on the
  camera beginning with directions and Follow on: directions starting,
  drive mode entered with them, Follow on again, a press from the
  untouched map). With Follow off the user's zoom is never changed.
- **(b)** A press during Whole route's look stores the pair it produces
  (the look's north up + top down changed by that button), and the look
  ends.
- **(c)** With no position yet, a pair on the camera shows standing about
  the free part's middle; at the first fix with Follow on the camera goes
  to the vehicle at once.
- **(d)** The arrow points straight up only with Follow on, locked, in
  Heading up (no way back or turn under way); otherwise it is turned to
  the projected heading (North up + Tilted, Follow off, the camera
  turning).
- **(e)** Directions starting while Follow is off turn Follow on (rule
  V26's "as today"): `dvSync` calls `driveFollowSet(true)` and returns;
  the page's own sync comes back with the situation's pair.

### Hooks outside the section (round 2)

`mapZoomAt`'s call of `dvZoomAt` (its comment), the comment of `mapInit`'s
pan line, `driveFollowTick` (the transmitter fit only with Follow on, in
`dvFollowTick`), `navPopAct`'s Whole route (`dvWhole()`), the tilt
button's CSS and markup, the `tilt` pictogram.

### Round 2's tests (2026-12-21, `tmp/nav/i1`, page as of commit 71c60667)

Headless Chromium with a software GPU on the development machine (shared
with other jobs: load average 30 - 35 on 16 cores during the runs), real
input (`Input.dispatchMouseEvent` / `dispatchTouchEvent`). n1, n2, n4, n9
and the older suites t1 - t8: the TEST receiver (46ae1524) with a fake
heimdall, the Auckland vector fixture and a static station; n3, n12,
old_rx and the c3 journeys: a TEST receiver built from a1df3be5 (the same
receiver code: 46ae1524 changed only *navigation.md*) with fresh settings,
the stand-in gpsd and New Zealand's road file, the receiver's own
directions. Each new
test was seen failing with a mutant of the page (`t/mut.py`, `i_*`).

| Test | What | Result | Mutant that made it fail |
|---|---|---|---|
| n1_drag | real mouse and touch drags, 12 bearings x Top down / Tilted x 4 sizes x 20 presses: the press's ground point at the release (MapLibre's `project()` and the camera model); Follow off, bearing / tilt / zoom / stored value unchanged | 16 / 16, 1,920 drags (233 pressed or ended above the fade); worst 0.83 px below the fade, 1.14 px for the fade's clause (both at 360 x 640, touch; 0.0000 px at the other sizes) | no clamp at the fade (2 of 4 at N=1); a drag back to the untouched map (the test stops: no camera) |
| n2_zoom | wheel, double-click, pinch (two real fingers), + / - with Follow off and on | 23 / 23; every case 0.0000 px | zooms about the free middle (4 failures, up to 634 px); a pinch about its middle of the moment (2.06 px) |
| n3_vehicle | a replayed drive (12 m/s, 40 s) with Follow off, every frame: the arrow vs `project()` of the vehicle, its turn, hidden outside the free part, the camera standing, no plane drawn by the frame loop, no frame while standing | 11 / 11 at 400 x 800, 800 x 400, 1400 x 900; worst 0.007 px, 0.005 degrees; 2,410 frames, 348 with the arrow hidden (400 x 800) | never hidden (645 wrong frames); not turned (78 degrees); the plane drawn every frame (2,396); frames while standing (362 in 6 s) |
| n4_states | Follow on from near (eased) and far (at once); the buttons with Follow off in every pair (the free middle's ground point kept, stored, bearing the heading of now); V31; the vehicle driven out, Follow from there; directions starting with Follow off; Whole route; directions ending; the stored value (old words, new form, garbage); reduced motion | 52 / 52; Follow on from 36 m eased over 6 frames (450 ms), from 717 m at once (1 frame); each button from each pair 0.0000 px, the bearing the heading of that moment; north up + tilted 0.0000 px from the middle | not stored with Follow off (8); never at once (3); directions leave Follow off (1); Whole route stored (2); north up + tilted at the heading-up anchor (5) |
| n9_buttons | the layout at 8 sizes, Day and Night, navigating or not, both pairs; tooltips, `aria-label`s, keyboard, contrast lit / unlit, the needle from pixels in four pairs, the attribution, no new words, the palette check | 189 / 189 | the tilt button 4 px from the compass (3) |
| n12_journey | from nothing (fresh profile): the search's pin, Directions, Drive; heading up and tilted behind the vehicle; a drag; the tilt button; the compass; Follow (the stored pair); the compass and the tilt button again; the vehicle driven out, Follow from there; Stop, a drag, Pick on the map (Follow on) - 400 x 800 touch, 1400 x 900 mouse, stills of every step | 15 / 15 at both | the drag back to the untouched map; directions leaving Follow off |
| old_rx | the page on a receiver built from a1df3be5: directions, both buttons, a drag, Follow, Whole route | 9 / 9, no page error | - |

The older suites, adapted (what changed and why): t1 measures Follow off
too (the anchor 0.5, every bearing, north up + tilted); t3 compares North
up + Top down with the build before (46ae1524, not part E's own older
page) and adds a drag with Follow off; t6 presses the two buttons and
reads the new labels and stored form, and a drag keeps the tilt; t9 became
n9 (fourteen targets, the dial no longer foreshortened); c3's k1 presses
the tilt button then the compass for its three looks; k3 presses the tilt
button and the compass for North up while back. t2, t5, t7, t8 unchanged.
Their results on the new page: t1 25 / 25 (worst 0.0003 px, Follow on
and off); t2 14 / 14; t3 90 checks, 1 and 3 failed in two runs - only the
picture-tile scenes' screenshots (`pic_s2` at 400 x 800 and 800 x 400:
the anti-aliasing of a few names, up to 1,628 px; one other scene by
1 px), and the build before compared with itself fails the same two
`pic_s2` scenes by the same pixel counts: the scene is not repeatable, the
other 87 checks (North up + Top down with Follow on and off, after leaving
each pair, the vector map's camera, styles, listeners) pass; t5
19 / 19; t6 45 / 45; t7 11 checks, 1 failed in each of two runs, each a
check the build before also failed on this machine under the same load
(the swing check with frames 333 ms apart; one frame at 44.8 m/s - the
build before's first run 50.7 m/s), passed by the build before in a third;
t8 32 / 32 (its first run 4 failed, the worst frame times, as did the
build before's run beside it); c3 k1 50 / 50 at 400 x 800 and 47 / 47 at
800 x 400; k3 not clean in three runs (4, 6 and 2 failures, none the same
twice: the bearing while turning at the moment of a still, the receiver's
U-turn card and its sentence late) - the build before failed the first of
them in the same conditions.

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
- Round 2 on a real phone: the replay's cost on a phone's CPU (here 2 -
  3 ms, 7 - 14 ms under 4x / 6x throttling), how a GPU canvas rasterizes
  the sharp canvas (here a software rasterizer: its work is not in the
  script times), whether Safari's coverage of a 1 px stroke and of thin
  filled outlines is the same as Chromium's (the reason for `DV_THIN`),
  and whether the hairlines' frame-to-frame steadiness holds there.
- The overlap exceptions were looked at as stills (the heat map under the
  route); `lrDraw`'s and `rgDraw`'s pictures over line work were not
  shown in a test scene.
- Round 2: a real phone's touch (the drags and pinches are Chromium's
  emulated touch events); a pinch or a drag while the vehicle and the
  camera move with Follow on (the drag puts the press's camera back
  first; tested only with the vehicle standing, n1); k3 (going the wrong
  way) clean on this machine - see the tests above; Follow on again while
  a V7 corner turn is under way (eased by `cbr`, not measured apart).
