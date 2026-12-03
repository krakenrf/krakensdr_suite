# Station identity: which receiver is this tab?

A user who manages several KrakenSDR stations in one browser asked for a way
to tell the tabs apart before switching to them, and for the station's name
to stay in view while the sidebar scrolls - optionally with a colour per
station, "without requiring a full theme redesign" (feature request,
2026-11-28). Both web pages - kraken_doa (8080) and heimdall (8070) - show
the same identity:

- **Tab title** `<name> · KrakenSDR` (kraken_doa) / `<name> · Heimdall`.
  `<name>` is the callsign; while it is empty or still the default
  "KrakenSDR", the page's host name (`location.hostname`), so two
  unconfigured stations still differ.
- **Favicon**: the station's swatch as a rounded square with a "K" (drawn as
  strokes, not a font) - the palette's dark surface with an azure K when no
  colour is set.
- **Badge** in the top bar: the swatch as a small chip plus `<name>`.
- **Band**: a 4 px strip of the swatch along the top edge of the window,
  only while a colour is set.

The colour marks identity only. It does not re-tint the interface:
the accent and the state colours keep their meaning (`kraken_doa_v2/docs/dev/theme.md`).

## The swatches

16 choices plus "none" (the default: the page looks as before). Ten plain
colours and six patterns, so 16 stations can differ by more than hue alone.

| id | name | pattern | colours |
|---|---|---|---|
| `red` | Red | solid | `#d6453d` |
| `orange` | Orange | solid | `#e67a22` |
| `yellow` | Yellow | solid | `#f0c419` |
| `lime` | Lime | solid | `#9bcf3a` |
| `green` | Green | solid | `#2e9b4f` |
| `teal` | Teal | solid | `#129c94` |
| `sky` | Sky | solid | `#3db7ea` |
| `blue` | Blue | solid | `#2f62d8` |
| `purple` | Purple | solid | `#7b4fd0` |
| `magenta` | Magenta | solid | `#c63fa9` |
| `hazard` | Hazard stripes | 45° stripes | `#f0c419` / `#1a1a1a` |
| `candy` | Candy stripes | 45° stripes | `#d6453d` / `#f4f4f4` |
| `checker` | Blue checker | checkerboard | `#2f62d8` / `#f4f4f4` |
| `dots` | Green dots | dots | `#2e9b4f` / `#f4f4f4` |
| `bars` | Orange bars | vertical bars | `#e67a22` / `#1a1a1a` |
| `grid` | Sky grid | grid | `#3db7ea` / `#10233d` |

The ids are the stored and wire values: never rename or reuse one; new
swatches go at the end.

## The shared code

`scripts/station-identity.js` is the canonical copy of the page code (MIT,
so both the Source Available kraken_doa page and the GPL heimdall page can
carry it). Both pages embed it **byte for byte** between its
`STATION IDENTITY (shared) BEGIN` / `END` lines, inside one of their own
`<script>` elements. Each receiver's C++ keeps exactly one list of the
accepted ids (`"none"` first, then the swatches in order) between
`STATION_SWATCH_IDS BEGIN` / `STATION_SWATCH_IDS END` comments.
`node scripts/check-station-identity.js` checks all of it (exit 0 = equal).

What it provides: `STN_SWATCHES`, `stnSwatch(id)`, `stnValidId(id)`,
`stnTileURL(id, u)` (a u x u PNG tile that repeats seamlessly, for CSS
backgrounds), `stnFaviconURL(id)` (64 x 64 PNG), `stnDisplayName(callsign,
host)`, `stnApplyHead(callsign, id, app)` (title + `<link rel="icon"
id="stn-favicon">`), `stnCacheLoad(key)` / `stnCacheSave(key, callsign, id)`.
Patterns are computed per pixel (4 x 4 supersampled), so they look the same
in every browser and tile without seams.

## Where the identity lives

**kraken_doa owns it.** The callsign is the existing Station Information
setting (`station_id`, `STATION_ID:<text>`, default "KrakenSDR"). The colour is
a new setting next to it:

1. `STATION_COLOR:<id>` - a control command like `STATION_ID:`; settings key
   `station_color`, type string, default `none`; it is part of the settings
   replay (`is_replayed_command`), so every open page and every new page gets
   it, and it is echoed to all pages like `STATION_ID:`. An id not in the
   list is refused (`CommandRejected`) and nothing changes. A saved value
   that is not in the list (a hand-edited file, a newer receiver's id) loads
   as `none`.
2. The page picks the colour in Station Information (below the Callsign):
   "Colour", a grid of 17 buttons (None + the 16), each showing its swatch,
   its name in `title` and `aria-label`; one is pressed (`aria-pressed` /
   radio-group semantics, arrow keys move). Choosing one sends
   `STATION_COLOR:<id>`; the page then follows the echo like every
   other setting.

**heimdall shows it, and keeps a copy.** kraken_doa sends it on 8092:

3. `{"command":"set_station_identity","callsign":"<text>","color":"<id>"}`.
   The callsign is a JSON string (escaped: `"` `\` and control characters),
   UTF-8, at most 64 bytes after heimdall strips control characters (it
   truncates at a UTF-8 character boundary, never inside one). An unknown
   color id is treated as `none` (not an error - a newer kraken_doa may know
   more ids). Reply as heimdall's other commands: `{"status":"success",...}`.
3a. **No command word may appear in the message.** heimdall's 8092 dispatcher
   picks the command by substring (`json_str.find("\"restart\"")`,
   `"\"get_status\""`, ...), so a callsign that IS a command word ("restart")
   would, framed by the JSON quotes, run that command - on every heimdall
   released so far, on every push. kraken_doa therefore always writes the
   callsign's first character, when it is ASCII, as a `\u00XX` escape
   (`"restart"` -> `"restart"`): valid JSON that decodes to the same
   text, and no `"<word>"` can form. heimdall's parser decodes `\uXXXX`
   (surrogate pairs too), and its dispatcher tests `set_station_identity`
   before every other command (also before `get_status` and `restart`).
   The color ids are not command words (keep it so when adding swatches).
4. kraken_doa sends it (a) once the control link to heimdall is up after
   kraken_doa starts, (b) every time it reconnects to heimdall (heimdall
   restarted), (c) whenever the callsign or the colour changes. It sends only
   the identity it has (never a default before its settings have loaded).
   An older heimdall answers with an error for the unknown command:
   kraken_doa ignores that reply (at most one log line per connection).
5. heimdall keeps it in memory and saves it in its settings file
   (`heimdall_settings.conf`, keys `station_callsign`, `station_color`), so
   its page shows the station even while kraken_doa is not running. Never
   set = callsign "" and color `none` (its page then shows the host name).
6. heimdall reports it: `get_status` carries
   `"station":{"callsign":"...","color":"..."}`, and its web page's state
   (the WebSocket state its page already reads) carries the same object;
   the page updates when it changes.
7. heimdall's page does not edit it: its badge's title says where to set it
   ("Set in the KrakenSDR DoA page: Station Information"). One owner, no
   two-way sync.

## The pages

8. Both pages call `stnApplyHead(callsign, color, app)` whenever either value
   arrives or changes (`app` = `KrakenSDR` / `Heimdall`), and once at load
   from the cache (`stnCacheLoad('kdoa.station')` /
   `stnCacheLoad('heimdall.station')`, saved with `stnCacheSave` on every
   change) so a reload shows the right tab before the receiver answers. The
   receiver's value always wins.
9. Both pages carry a static `<link rel="icon" id="stn-favicon">` in `<head>`
   (the "none" icon as a data URL, or any small data URL) so the browser
   never asks the receiver for `/favicon.ico` (both servers answer unknown
   paths with the whole page).
10. **Badge**: in kraken_doa the first thing after the ☰ menu button in the
    top bar; in heimdall right after the "Heimdall" title in its header. A
    chip in the bar's style (the palette's tokens; *sidebar.md* rules: no
    emoji, the `.ic` icon set if an icon is used at all): the swatch as a
    12 x 12 rounded square (`background-image: url(stnTileURL(id, 6))`,
    left out when the colour is `none`) and `<name>` in `--t0`, cut with an
    ellipsis after ~16 characters (full name in `title`). In kraken_doa a
    click opens the Station Information box (sidebar shown, box expanded,
    scrolled into view, the Callsign field focused); on the phone layout the
    badge shows the swatch and at most ~8 characters. It must not change the
    top bar's height at 1366 / 1920 / 2560 px widths.
11. **Band**: a 4 px element fixed to the top of the window, full width,
    above the page's content and below its dialogs, `pointer-events: none`,
    background `url(stnTileURL(id, 8))` repeating at `background-position:
    0 50%`; hidden when the colour is `none`. It takes no layout space (the
    page's layout is unchanged with and without it). kraken_doa: also shown
    in drive mode and on the phone layout.
12. The callsign is user text: it reaches the DOM only through `textContent`
    / `title` / `document.title`, never `innerHTML` or an attribute built
    as HTML.
13. The swatch colours are an identity palette, like the data colours
    (VFO colours etc.): not part of the theme tokens, exempt from
    `tools/theme_palette.py --check`'s count of stray literals (the shared
    block is skipped as a whole).
