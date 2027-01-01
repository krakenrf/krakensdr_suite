# KPlot: the line plots of both pages

`scripts/kplot.js` (about 500 lines, MIT, no dependency) draws every line plot on a time / frequency / lag axis:
kraken_doa's main spectrum, the Timeline's recorded spectrum and the telemetry history; heimdall's phase history and
cross-correlation. It took uPlot 1.6.30's place. Written from what the pages need, not from uPlot's source.
(Sweep mode, the independent panes, the waterfall and the DoA plots have their own canvas code.)

Both pages embed it byte for byte. Edit `scripts/kplot.js`, then:

```bash
node scripts/check-kplot.js --write    # copies it into both pages; without --write it only checks
```

The `consistency` suite runs the check; the `page` suite's `plots` group tests it in a browser.

## Use

`new KPlot(options, [xs, ys1, ys2, ...], parentElement)`; xs ascending, `null` / NaN = a gap.

| Option | |
|---|---|
| `width`, `height` | CSS pixels, the legend not included |
| `padding` | `[top, right, bottom, left]`, `[17, 25, 0, 0]` |
| `scales.x` | `range` (array or function; default: the data's), `time: true` = epoch seconds, ticks on round local times |
| `scales.y` | `range`: a function is asked at every change and wins over `setScale`; an array is the start, until `setScale('y')` |
| `axes` | `[x, y]`, each `stroke` (labels), `font`, `size` (room, 50), `grid.stroke`, `ticks.stroke`, `space` (least px between ticks), `minStep`, `splits` (fixed ticks), `values(u, ticks)` -> texts |
| `series` | `[{}, ...]`, the first is x: `stroke` (colour or function), `width`, `fill` (down to 0), `label`, `points: {show, size, fill}` (default: dots where they have room) |
| `bands` | `[{series: [upper, lower], fill}]` |
| `cursor` | `show: false`; `x: false` / `y: false` = without that line; `points: {size, fill}`; `drag: {x: true}` = zoom by dragging |
| `legend.show` | names under the plot, a click hides a trace |
| `hooks` | arrays of functions: `ready(u)`, `setSize(u)`, `draw(u)` (after the traces), `setCursor(u)`, `zoom(u, min, max)` (the user's drag only) |

`setData`, `setScale(key, {min, max})`, `setSize({width, height})`, `redraw()`, `batch(fn)`, `destroy()`,
`valToPos(v, key, canvasPixels)`, `posToVal(p, key)`; `over` (the element on the plot area), `bbox` (the plot area in
canvas pixels), `ctx`, `root`, `scales`, `data`, `cursor`. Call `destroy()` on a plot you drop.

## Decisions

- **Scales change at once, the picture at the end of the caller's task** (several changes, one picture); `batch()`
  paints before it returns. The tuning bars are placed with `valToPos` right after the data: they must never see the
  last frame's scale.
- **The plot area is where uPlot had it** (50 px left, 17 top, 25 right, 50 bottom; whole device pixels): the
  waterfall, the tuning bars and every click are mapped through it.
- **The trace is stroked in pieces of 48 points.** One path over the whole width costs the browser's rasterizer twice
  as much (2250 points at 3 px: 10.1 ms in one, 4.5 ms in pieces of 64).
- **Axes are kept in a second canvas** once the same ones are wanted twice; while the view pans they are drawn directly.
- **More than two points a pixel:** each pixel column's first, lowest, highest and last point, so a narrow peak stays.
- The main spectrum has no pointer lines: the tuning bars' canvas lies over it and has the pointer.

## Measured against uPlot 1.6.30

ms per frame, median of 5 runs in alternating order; headless Chromium 1243 on a 4-core x86 cloud machine without a GPU,
every frame rasterized. Not measured on a Pi, a phone or with a GPU.

| | uPlot, 1x | KPlot, 1x | uPlot, 2x screen | KPlot, 2x screen |
|---|---|---|---|---|
| Main spectrum, standing | 6.03 | 2.25 | 13.41 | 4.98 |
| Main spectrum, panning | 5.96 | 2.23 | 13.41 | 4.92 |
| 16384 points | 9.90 | 4.88 | 27.76 | 11.12 |
| Phase history | 1.08 | 0.39 | 2.88 | 0.87 |
| Cross-correlation | 0.35 | 0.33 | 0.67 | 0.70 |
| Creating a plot | 1.29 | 0.90 | 3.32 | 2.09 |

The whole page with a live spectrum (20 frames a second, 1600 x 1000, software drawing): 0.38 cores with uPlot, 0.36
with KPlot; the plot is a small part of what the page does.
