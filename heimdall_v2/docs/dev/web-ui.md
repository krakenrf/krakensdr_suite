# The web page (port 8070)

`heimdall_v2/index.html` is heimdall's own page: the array's calibration,
tuning, the noise source and checks, the element count, RTL-TCP, the
Wideband board, forward compensation and the live graphs. This file covers
how it is served, its layout and look, and how it was tested.

## Serving

- `html_loader.cpp` reads `index.html` from the working directory **once at
  startup** (`main.cpp`; in generic RTL-SDR mode once more after the dongles
  are open, so `{{SERIALS}}` lists them) and replaces `{{NUM_DEVICES}}`,
  `{{CORRELATION_SIZE}}`, `{{REF_CHANNEL}}` and `{{SERIALS}}` everywhere in
  the file - don't write those strings anywhere else in it. An edit needs a
  heimdall restart (no rebuild); the page also runs with the placeholders
  unreplaced (`parseTemplateVar`, the serial fallback).
- `web_server.cpp`: `GET /*` the page (no-store), `GET /s2p_files`, `POST
  /s2p_upload?name=`, `POST /s2p_delete?name=` (Origin checked), and the
  WebSocket: a binary frame per broadcast (`build_correlation_message` in
  `correlation.cpp` <-> `processData`) and a `STATE:{json}` text frame on
  connect and at a low rate (`build_state_message` <-> `handleTextMessage`).
- The page sends plain text commands: `FFT_ENABLE` / `_DISABLE`,
  `BIAS_TEE_ENABLE` / `_DISABLE`, `PER_BIN_ENABLE` / `_DISABLE`,
  `ANT_BIAS_MASK:<mask>`, `SDR_SETTINGS:{"frequency":Hz}` /
  `{"gain":dB|-1}`, `RTL_TCP_CHANNEL:<n>`, `NUM_ELEMENTS:<n>`,
  `PERIODIC_RECAL_ENABLE` / `_DISABLE`, `PERIODIC_RECAL_PERIOD:<min>`,
  `CHECK_CAL`, `FORCE_RECAL`, `FWD_COMP_ENABLE` / `_DISABLE`,
  `FWD_COMP_AMP_ON` / `_OFF`, `FWD_COMP_FILE:<ch>:<file>`, `RESTART`
  (answered `RESTART_REPLY:{ok,message}`; STATE `restart_available`),
  `CAL_SCRAMBLE` (answered `CAL_REPLY`, as the other manual calibration
  commands).
- **Restart heimdall** (2026-12-17; bottom of the Calibration card, a
  `uiConfirm` worded for the calibration mode): `RESTART` ->
  `request_supervised_restart()` (`core/restart.hpp`, shared with the
  control port's `restart`); refused without a supervisor
  (`KRAKEN_RESTART_EXIT`), and the button is then disabled with the reason
  in its title. An older heimdall sends no `restart_available`: the row is
  hidden. The socket closes and `connect()` reconnects to the new process
  (`restartPending` cleared in `onopen`). Purpose: fresh sample lags
  (*manual-calibration.md*, *Lag shift and scramble*).
- **Scramble lags** (2026-12-21; manual calibration block, next to Clear):
  `CAL_SCRAMBLE` -> `manual_cal_scramble_lags(100, 50 ppm)` (the 8092
  `scramble_lags` defaults). Disabled with the step buttons, and while a
  shift runs (STATE `lag_shift.active`; the step buttons and Check
  Calibration too); the Step line then reads "Scramble lags · N s left". A
  refusal opens the `uiAlert` like the steps. Tested in headless Chromium
  (w_lag `t_lag_page.py`: the click sends CAL_SCRAMBLE, the lags move by
  the reply's samples).
- **Cross-Correlation zoom** (2026-12-17, Carl: "autozoom into the
  Cross-Correlation graphs so we can see the peak moving"; `#xc-zoom`,
  `localStorage` `heimdall.xcZoom`): Auto | +-16 | +-64 | +-256 | Full.
  Auto (`xcWindow`) shows lag 0 and the last peak with a margin of
  max(16, |peak| / 4) samples; it widens at once and narrows by 15 % of the
  difference per frame. The peak (`xcPeak`) is the frame's maximum when it is
  >= `XC_PEAK_RATIO` (6) x the frame's mean - otherwise the last peak is
  kept and the readout is blank. Measured on the fake rig (32 frames each):
  noise source off, uncorrelated inputs 2.0-2.6x (a first rule of 2x took
  random maxima such as +9947 for peaks); noise source on ~108x. FFT off
  sends zeros (no peak). Fixed ranges are
  centred on lag 0. A drag zoom still wins for its graph until a
  double-click, which goes back to the setting. A drag is told from our
  own zoom by VALUE: each graph keeps the window `xcApply` gave it
  (`applied`) and the `setScale` hook counts only a different, non-full
  range as a drag. (A flag set around our `setScale` call did not work:
  uPlot commits the scale later, after the flag was cleared, so every Auto
  window was taken for a drag and froze - caught by the rig test.) Each graph's title shows
  "peak <lag>". The data is full resolution within +-25 samples of the
  measured lag (`build_correlation_message`), so +-16 shows every sample.
- `ANT_BIAS_MASK:<mask>` and the control port's `set_antenna_bias_tees`
  (2026-11-18, for the DoA client's top-bar Bias tee button) share one
  path, `request_antenna_bias_tees()` in `sdr_init.cpp`: the generic
  RTL-SDR refusal (its wording, `GENERIC_NO_GPIO_REASON`, is also
  `generic_refused`'s), `apply_antenna_bias_tees()`, `settings::save()`.
  STATE gained `antenna_bias_tees_available` and `antenna_bias_tee_reserved`
  (as in the 8092 status; the page does not use them yet - it hides the
  bias tees itself for generic RTL-SDRs and the Wideband variant).
  `apply_antenna_bias_tees()` now also clears bit 7: an 8th channel has no
  GPIO (GPIO8 doesn't exist), but its bit was stored and reported as on.
- It must work without internet: uPlot is inlined (the first `<script>` and
  `<style>`, vendored unchanged), no fonts or files from elsewhere. Server
  text goes into the page with `textContent` only.

## Look (2026-11-18)

The user asked for the two pages to match: heimdall's page had kept its old
light look with emoji headings and paragraphs of explanation after the
client page was redesigned. It now follows the client's palette and rules:

- **Palette**: the same tokens with the same values in the page's own
  `:root` (`--s0..s5` surfaces, `--l1..l5` lines, `--t6..t0` text, `--ac-*`
  accent, `--ok-* / --warn-* / --bad-* / --spec-*` states); the reasoning and
  the roles are in `../../../kraken_doa_v2/docs/dev/theme.md`. Every colour in
  the page's CSS is a `var()`; three page values sit after the tokens in
  `:root` (`--on-fill` white text on a fill, `--sw-on` the client's green of
  a switch that is on, `--shadow`). Washes and rings are `color-mix()` of a
  token. The graphs (canvas) take the tokens' hex from `PAL` in the script.
  The channels' line colours (`hsl(ch * 60, 70%, 50%)`) are data colours and
  stayed as they were.
- **Text**: the client's "Rules for controls and text"
  (`../../../kraken_doa_v2/docs/dev/sidebar.md`): labels of one to three
  words without colons, states in a few words, everything else in a `?` help
  tip (`<span class="help">?<span class="tip">…</span></span>`, opened on
  hover, focus or a tap, shown in the tips' layer above the `?`; *Help tips*
  below) or a `title`. Readouts that carry numbers (the phase line under the graph, the
  Wideband board) stay as they are. No emoji: the few icons are inline SVG
  drawn for this page in the client's icon style (16 x 16, `stroke-width
  1.6`, `currentColor`; `ICONS` in the script, filled into
  `[data-ico]`).
- **Controls**: the client's looks - `.btn` (`.primary` the card's main
  action, `.danger` destructive), switches (`input.sw`) for every on / off
  setting, rows of a 108 px label column, a control and a unit, status lines
  (`.kv`), cards with a header bar like the client's sidebar boxes, status
  chips as dark pills with a dot in the state's colour; Arial 14 px, titles
  13.5 px, labels and controls 12.5 px.

## Layout

- **Top bar**: "Heimdall", the station badge (*Station identity* below),
  then the chips - `Wideband` (only with
  `--wideband`), the calibration, the connection (`#txt`: Connecting… /
  Connected / Disconnected / No data) - and at the right **Open DoA Client**
  (`https://<host>:8080/`, the counterpart of the client's "Open Heimdall
  Server") and the version (`#version-line`, details in its title). The bar
  is sticky on the desktop.
- **Banners** under it, a state in a few words with the rest in the title:
  KerberosSDR (`#kerberos-banner`, the client's wording: uncalibrated /
  calibrating / stale say to disconnect ALL antennas and run Full
  Recalibration; in manual calibration mode the same element says "Manual
  calibration ·" and the state, with a coherence loss of the last 2 min,
  `applyManualState`) and the mode (`#mode-banner`: wideband scan, independent,
  generic RTL-SDR with the receiver count).
- **Left column** (330 px): Status (config, update rate, what is active),
  Tuning, Calibration Settings (the calibration Mode auto / manual, noise
  source, FFT graphs, per-bin EQ, the periodic check and its counters), Array Elements (the count, the bias
  tees), RTL-TCP, Wideband Board (only with `--wideband`), Forward
  Compensation. **Right**: Calibration (the channel table, Check Calibration,
  Full Recalibration, the last check; in manual calibration mode the
  Manual calibration block instead of Full Recalibration: Sync Samples,
  Calibrate Phase, Full Calibration, Clear, Scramble lags, and the state,
  what is applied, the step in progress, the last result and the
  measurement per channel), Phase History, Cross-Correlation. The
  page is at most 1480 px wide, centred. The graphs follow their card's
  width (a resize handler calls `setSize`).
- **Phone** (<= 860 px, or a coarse pointer): one column - Calibration,
  Status, the control cards, then the graphs -, the table scrolls sideways
  inside its frame, buttons / selects / switches at least 32 px, the `?` has
  a 36 px touch area, and the top bar scrolls away with the page.
- What hides when: generic RTL-SDRs hide the noise source, per-bin EQ, the
  periodic check, the bias tees, the Array Elements card and the calibration
  buttons (`applyGenericState`); the Wideband variant hides the bias tees;
  plain `--kerberos` disables the noise source, the periodic check and Check
  Calibration, and locks the Mode selector at manual. Manual calibration
  mode (`applyManualState`, `docs/dev/manual-calibration.md`): the switches
  are never locked by a calibration (no `lockForRecal` on Set / mode
  change, the switches unlock at once), the noise source and FFT switches
  are disabled while a step runs, the periodic check is disabled, the step
  buttons are disabled while a step or a check runs (Calibrate Phase also
  until the samples are synchronised, Apply until something was measured);
  a command's refusal (`CAL_REPLY` with ok false) opens a `uiAlert` with the
  reason; switching to auto asks first (`uiConfirm`: a full calibration
  starts) and locks the switches until it is done. The last check reads
  "Out of tolerance" instead of "Drifted, recalibrating".

### The calibration chip

`updateCalChip` names the phase calibration's state in the client's words and
colours (its `updateCalIndicator`): Waiting (grey), Measuring (amber),
Applying (azure), Verifying (violet), Converged (green), Cooldown (amber),
with " (Noise On)" while the noise source is on. The state is the low byte of
`status_info` in the binary frame (one value for every channel); heimdall
sends 1 for state 0 while the lag servo runs, so 1 with a channel whose lag
hasn't converged reads as Waiting. State 6 (the per-bin EQ measurement) has
no name in the client and reads "Per-bin EQ" (amber). Outside coherent mode
and with generic RTL-SDRs the chip says Disabled. The bar takes a light wash
and a 2 px lower edge of the state's colour (`.top.cal-*`, as the client's
`.top-bar.cal-*`). The card's own chip (`#comp-status`) says whether
compensation is running (Compensating / All stable).

### Where the old page's parts went

| Old | Now |
|---|---|
| Title, Wideband badge, Config line, Status line (connection text + FPS line with emoji flags) | Top bar; `#config-info` and `#stats` / `#stats-flags` in Status; the frequency, gain and RTL-TCP channel the FPS line repeated are in their cards |
| System Controls: FFT, Noise Source, Per-Bin, Periodic Calibration Check (checkboxes, coloured status boxes, notes) | Calibration Settings: switches with their state beside them, notes in `?` |
| Antenna Bias Tees | Array Elements, "Bias tees" (a switch per channel) |
| SDR Settings ("Current: …") | Tuning ("Frequency now", "Gain now") |
| RTL-TCP Output Control | RTL-TCP (Source, Server, Streaming) |
| Array Elements (+ hardware notes) | Array Elements, notes in its `?` (with the Windows `--kerberos_sw` line) |
| Forward Phase Compensation (S2P) | Forward Compensation; the explanation in `?`, the folder as a line |
| Compensation Status (table, buttons, notes, last check) | Calibration; column notes in the header titles and the card's `?` |
| Phase History, the correlation plots, the zoom hint | Phase History, Cross-Correlation (zoom hint in its `?`) |
| Version line at the bottom | Top bar, right |

Every element id of the old page is kept, so the script's logic is the old
one; what changed is markup, CSS and the texts it writes.

### Dialogs (2026-11-18)

The page never uses the browser's `confirm` / `alert` / `prompt` (the user
asked for styled popups in the software itself instead of the browser's).
It has its own dialog in the page's look: a backdrop, a card with an icon
and a title, one paragraph of text, the buttons at the right, and a `?`
for a longer explanation.

- `uiConfirm({title, text, ok, danger, help, icon, returnTo})` returns a
  `Promise<boolean>`; `uiAlert({title, text, kind, help, icon, returnTo})`
  (`kind` `info` / `warn` / `bad`) a `Promise<void>` with one **OK**.
  The title names the thing, the text carries the specifics and
  consequences, the buttons are **Cancel** and the action's verb - never OK
  for a question. All text is set with `textContent`.
- **Focus**: a `danger` action (it interrupts reception, needs hands on the
  hardware or can't be undone) is drawn in `.btn.danger` and opens with the
  focus on Cancel, so a stray Enter cancels; a harmless one opens on the
  action. Esc and a press on the backdrop cancel, Enter presses the focused
  button, Tab stays inside, the rest of the page is `inert` meanwhile, and
  on close the focus goes back to the element that had it (`returnTo`
  overrides: the frequency alert returns to the frequency box).
- **Queue**: a request while one is open waits for it to close.
- **Not blocking**: the browser's dialogs stopped the script; these don't.
  A caller `await`s, so it decides what it asks for before opening (the
  chosen element count, the file name, KerberosSDR or not), checks the
  connection again after a yes, and restores a control on a no (the
  element-count select goes back to the count in use; while its question is
  open a STATE leaves the select alone). STATE and frames keep updating the
  page underneath an open dialog.
- It is over the page (z-index 300, over the sticky bar); its help tip shows
  over it, in the tips' layer (*Help tips*). Phone: the card fits 320 px, buttons are at least
  40 px high and wrap.

The converted sites:

| Where | Title | Buttons | On yes |
|---|---|---|---|
| Array Elements select | Change element count | Cancel / **Change** (danger) | `NUM_ELEMENTS:<n>` |
| Forward Compensation, a file's delete | Delete file | Cancel / **Delete** (danger) | `POST s2p_delete?name=` |
| Tuning, Set / Enter out of range | Frequency out of range | OK | nothing (as before) |
| Full Recalibration, plain `--kerberos` | KerberosSDR calibration | Cancel / **Recalibrate** (danger) | `FORCE_RECAL` |
| Full Recalibration, otherwise | Full recalibration | Cancel / **Recalibrate** (danger) | `FORCE_RECAL` |

Small fixes made on the way: the phase graph's x axis was a time axis (it
showed "1/1/70" times) and counts updates now; "No data" (was "Waiting for C
program...") came up whenever the per-second frame counter had just
restarted, so it uses a total now; the lag table's states read Measuring /
Servo / Converged instead of upper case.

## Help tips (2026-12-03)

The user reported that tooltips showed under the mouse and under other
elements, hidden and hard to read, and asked for them on top. Measured on
this page (headless Chromium, every `?` by hover, focus and tap, the dialog's
`?`, each window edge, the sticky bar, a phone, a window smaller than a
tip):

- **Under the pointer**: `tipPlace` put the tip below the `?`, so the
  cursor's image (it hangs down and to the right of the pointer) or the
  finger lay over its first lines - every hover and every tap.
- **Under other elements, see-through**: the tip was a child of its `?`, so
  it lived in its row's stacking context. The noise source / FFT graphs /
  per-bin EQ rows get `.disabled` (opacity .5) while the page is connecting
  and during every calibration: an open tip there (keyboard focus, or pinned
  when a calibration starts) was drawn at half opacity and the later rows,
  their switches and `?`s painted over it.
- **Under the scroll bar**: the window size came from `innerWidth` /
  `innerHeight`, which include a classic scroll bar, so a tip near the right
  edge ended 7 px under it.

Now:

- **One layer**: while a tip shows, its `.tip` element moves into
  `#tip-layer` (fixed, `z-index` 1000, a child of `<body>`, never made
  `inert` by the dialog; nothing newer than the page already uses, so no
  fallback is needed) and goes back into its `?` when it closes. No
  row, card, sticky bar, band or dialog can paint over it, fade it or clip
  it. The `?`'s markup, attributes, look and text are unchanged; `.wide`
  goes onto the tip while it is in the layer. Code that changes a tip's
  text by id still works while it is open (`kerberos-sw-win`); the `?`
  keeps its tip as `tipEl`.
- **Placement** (`tipPos`, a pure function): above the `?`, centred on it
  and kept 8 px inside the window (`clientWidth` / `clientHeight`, without
  scroll bars); below only without room above; beside it when neither has
  room. It stays 6 px clear of the `?` and of the cursor box: the arrow /
  help cursor's image (hotspot at the top left, 16 x 24 px) anywhere the
  pointer can still go on the `?` and its touch area (the phone layout's
  `::after`, read from the CSS), or a finger round a tap (32 x 64 px,
  mostly below the touch point). Without room for that it keeps clear of
  where the pointer is and the `?`, then of the `?` alone; with no room at
  all (a tip taller than the window) it goes over them, inside the window.
  Keyboard focus has no pointer: only the `?`. The pointer is kept relative
  to its `?`, so a scroll re-places an open tip with its `?` as before.
  The page has no tip on a large control (the `title`s stay the browser's
  own tooltips, which are on top and placed by the browser), so there is no
  pointer-anchored mode.
- **A tip in the layer exists only while its `?` is rendered**: every child
  of `#tip-layer` has an owner that is connected and has a box. A tip that
  left its `?` would otherwise outlive it - pinned, on a card a STATE update
  hides, it stayed on the page, and a scroll put it in the window's corner.
  One place enforces it: while a tip is open a frame loop (`tipWatchStep`,
  `requestAnimationFrame`; none runs on the idle page) checks the owner, and
  `tipPlace` refuses an owner without a box. A `?` hidden (an ancestor's
  `display:none` / `hidden`), removed or rebuilt takes its tip back within a
  frame and unpins it; shown again it stays closed. The same loop re-places
  the tip when its `?` moves (a banner or the Wideband card appearing above
  it - the tip follows, as it does on a scroll), when its text changes its
  size (`kerberos-sw-win`: an open tip above its `?` grows towards it) or
  when the window's size changes; a `?` moved out of the window closes it,
  as a scroll does. Today's page paths that hide a `?`: `applyWidebandState`
  (the Wideband card, the bias tees), `applyGenericState` (the noise source,
  per-bin EQ, periodic check and bias tees rows, the Array Elements card) -
  both from STATE, so a tip pinned before the first STATE after a connect is
  the reachable case; the dialog removes its `?` only after `tipClose`. No
  code rebuilds a `?` with `innerHTML`; one rebuilt while its tip is open
  would come back without its text (the text is in the layer at that
  moment), so build them once in the markup or with `createElement`.
- Everything else as before: hover opens and leaving closes, a press or
  Enter / Space pins, a press elsewhere and Esc close, a scroll moves it
  and closes it when its `?` leaves the window, focus opens and blur
  closes, a tap opens and pins. The `?`s of disabled rows still don't
  answer the pointer (`pointer-events:none`), only focus.

Tests (scratch, no heimdall: the page from a static server, its WebSocket
failing): the check samples 96 points of the open tip with
`elementsFromPoint` while every element takes pointer events (paint order),
multiplies the opacity of the tip and its ancestors, and intersects it with
the cursor box and the `?`. 154 measurements (1600 x 900, 1280 x 720, a
390 x 844 phone with touch, 360 x 240): before 5 painted over, 5
see-through, 113 under the cursor box, 12 under the scroll bar; after none.
In 360 x 240 a long tip has no place clear of the `?` (listed, not fails).
`tipPos` with 200 000 random cases (window, `?`, touch area, tip size,
pointer or finger): inside the window when it fits, clear of the cursor box
and the `?` when some place is, above whenever above fits, centred on the
`?`; ten mutants (below first, the cursor box ignored, no clamp, no gap,
...) each caught. 36 behaviour checks with real mouse, key and touch events
before and after (the old page fails only "above the finger"); the tips'
computed look identical before and after. The layer's invariant: a tip
opened by hover, focus, a press and a tap, then its `?` hidden by the two
STATE paths, a hidden card, the `?` removed, its parent's `innerHTML`
rebuilt, or the dialog closed by its Cancel button - each time no tip
shows, the layer is empty, the tip is back in its (possibly detached) `?`,
a scroll doesn't bring it back and no loop runs; a pinned tip follows its
`?` when the mode banner appears, closes when a layout shift moves it out
of the window, is re-placed clear of its `?` when its text grows and inside
the window on a resize (95 checks; with the enforcement removed 36 fail;
Chromium blurs a focused `?` that is hidden, so the focus cases pass even
then). Not seen: Firefox / Safari, a real touch screen.

## Station identity (2026-11-28)

A user with several stations in one browser asked to tell the tabs apart;
the contract for both pages is `../../../docs/dev/station-identity.md`.
kraken_doa owns the identity (Station Information: callsign and colour) and
sends it to heimdall (8092 `set_station_identity`); heimdall saves it
(`station_callsign` / `station_color`, `configuration.md`) and its page only
shows it.

- **Server**: `src/core/station_identity.*` - the one C++ list of swatch ids
  (`STATION_SWATCH_IDS`), the identity under its own mutex, the callsign's
  JSON-string decoder and sanitizer, `station::json()`. The 8092 status and
  STATE carry `"station":{"callsign","color"}`; the uWS timer re-sends STATE
  at once when `station::generation()` moves (else every second as before).
- **Head**: right after `<title>`, a static `<link rel="icon"
  id="stn-favicon">` (the "none" icon as a PNG data URL, so the browser never
  asks for `/favicon.ico` - this server answers every path with the page)
  and a `<script>` with the shared block (`scripts/station-identity.js`,
  byte for byte; `node scripts/check-station-identity.js`) plus one line
  that applies the cached identity (`stnCacheLoad('heimdall.station')`) -
  so a reload has its title and icon before the WebSocket answers.
- **Badge** `#stn-badge` right after the `<h1>`: a dark pill like the chips
  (`--s1`, the chips' border, `--t0` text, 26 px), the swatch as a 12 x 12
  rounded square (`stnTileURL(id, 6)`, hidden with no colour) and the name
  (`stnDisplayName`: the callsign, or the host name while it is empty or
  "KrakenSDR") cut with an ellipsis at 16 characters (8 on the phone
  layout). Read-only: its title is the full name and "Set in the KrakenSDR
  DoA page: Station Information".
- **Band** `#stn-band`, the first element of `<body>`: fixed, top 0, full
  width, 4 px, `z-index` 50 (over the sticky bar's 20, under the dialogs'
  300 and the tips' layer, 1000), `pointer-events:none`, `stnTileURL(id, 8)` repeated
  at `0 50%`; hidden with no colour. It takes no layout space.
- **Script**: `applyStationState` (from `handleTextMessage`) takes
  `STATE.station`, saves it to the cache and calls `showStation` (head,
  badge, band) when it changed. The callsign reaches the DOM only through
  `textContent`, `title` and `document.title`. The swatch images are an
  identity palette, not theme colours (the shared block draws them).

Tests: heimdall can't run without opening dongles (no dry-run path), and
the bench's KrakenSDR belonged to a live stack, so these ran on a test-only
harness built outside the repository: every heimdall object file of a
scratch build on test ports, `main()` renamed away, a harness `main` that
starts only the settings, the 8092 server, the status broadcaster and the
web server, and every librtlsdr / libusb symbol replaced by a stub (no USB
library linked). The control server, settings and web server are the real
code. A C++ table of the parser (58 checks: every escape, surrogate pairs
and lone surrogates, invalid escapes and raw UTF-8, the 64-byte cap at 2-,
3- and 4-byte characters, control characters, missing / `null` /
non-string fields, unknown colours, nested and repeated keys, command words
as callsigns, deep nesting) under ASan / UBSan; over 8092 (53 checks):
command words as callsigns - escaped and raw - only set the identity (the
harness had `KRAKEN_RESTART_EXIT` set, so a misdispatched `restart` would
have exited), a malformed command naming it is refused, 400 random UTF-8
strings round-trip JSON -> command -> get_status -> JSON against an
independent sanitizer, hostile callsigns keep the status valid JSON, STATE
carries the object and follows a change within 50 ms, persistence across
restarts (spaces, `#`, `=`, quotes), an unknown saved colour -> none, an
old file without the keys -> "" / none, other commands still answered; the
page in headless Chromium (32 checks): `<host> · Heimdall` with no
identity, `<callsign> · Heimdall` after a set, a different favicon for
each of the 16 swatches and none, `<img src=x onerror=alert(1)>"'&` as
literal text (no element), the band 4 px / fixed / no pointer events and
only with a colour, the header and page layout identical with and without
the band, the top bar 52 px at 1366 / 1920 / 2560 px with and without the
badge, 8 characters on a 400 px phone, the cached title / icon / badge at
DOMContentLoaded and the receiver's value winning after it, no
`/favicon.ico` request, no page errors. Not run: a real heimdall on
hardware, a real kraken_doa sending the command, Firefox / Safari.

## Tests (2026-11-18)

No heimdall could run for this (it needs the hardware, and the live one was
not to be touched). The page was tested in headless Chromium against a
static copy with `html_loader`'s substitutions, with `WebSocket` replaced
before the page's scripts (DevTools `Page.addScriptToEvaluateOnNewDocument`)
by a fake that the test feeds STATE text frames and binary frames built in
the `build_correlation_message` layout, plus fake s2p routes and recorded
`confirm` / `alert`. Scratch `test_heimdall.py`, 173 checks, real mouse, key
and touch events:

- the palette equals the client's (all 45 tokens); no colour literal in the
  page's CSS outside `:root`; every `var()` defined; the script's only hex
  colours are `PAL`'s; no colour in the markup; uPlot and the template
  placeholders unchanged; no external resource;
- every id of the old page (66 + 49 per channel) exists, no duplicates; all
  18 command words of the old page are sent by a control here - each switch,
  button, Enter key, select (by keyboard) and the confirm-cancel paths;
  upload, delete and rescan hit the same routes;
- fixtures: connecting, no data, disconnected and the automatic reconnect;
  lag measuring, servo, phase measuring, applying, verifying, cooldown,
  per-bin EQ, converged (chip text and colour, the bar, the table's colours,
  the controls locking and unlocking); a drifted / no-verdict check and a
  broken STATE; KerberosSDR uncalibrated / calibrating / stale / calibrated /
  with switches; the Wideband variant (badge, card, 6668 MHz range, an
  alarm); wideband scan and independent mode; `--ext_noise`; Windows; 4, 5
  and 8 channels; generic RTL-SDRs with 3 and 1 dongles; server text with
  HTML in it everywhere (escaped); the file with its placeholders unreplaced;
- text: nothing over 40 characters outside tips, readouts and banners;
  labels, titles, buttons and chips one to three words, no colons; no emoji
  in the file or on the page; icons 16 x 16 / 1.6 / currentColor; the type
  scale and the surfaces' colours computed as the client's;
- every `?` opens on hover inside the window, a click pins it, a click
  elsewhere, Escape and scrolling it off close it; it follows a scroll;
- 1900, 1280, 400 px: no sideways scroll, no overlapping cards or parts of a
  row, nothing out of a card, the graphs inside their cards, at most 1480 px
  centred; on the phone one column with every target >= 32 px, tapped tips
  inside the screen, a tapped switch sends its command; no JS errors.

Looked at next to the client's screenshots: every fixture at 1280 px, the
1900 px page, the phone page and its tips.

The dialogs (2026-11-18), same setup but without the `confirm` / `alert`
stand-ins, so a native dialog would really open (a watchdog listens for
`Page.javascriptDialogOpening`, dismisses it and fails the run; checked
with a deliberate one). Scratch `test_hdlg.py`, 102 checks, and the 173
above now pressing the dialog's buttons (178): the component (focus on
Cancel / on the action, Esc, backdrop, Cancel, Enter, the alert, a queue of
three, the Tab trap both ways, focus back on the opener, ARIA, `<img
onerror>` shown as text, its own `?` on top); each site by real clicks,
keys and taps - Esc / backdrop / Cancel send nothing and put the select
back, the action sends exactly the old command, a dialog opened by Enter
isn't answered by the same Enter, a lost connection sends nothing, STATE
and frames while open break nothing; 400 and 320 px (inside the screen,
40 px buttons, no sideways scroll); no source call to `alert(` /
`confirm(` / `prompt(`. On the way: the correlation graphs' grid had a
330 px minimum column, which made the page 353 px wide on a 320 px phone
(`minmax(min(330px,100%),1fr)` now). Not seen: a real heimdall and
real hardware states (only the fixtures above), Firefox / Safari, a Pi's
display.
