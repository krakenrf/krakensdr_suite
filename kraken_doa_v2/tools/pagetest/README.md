# Page-test kit

Test tooling for kraken_doa (not shipped; not in the Docker image): a TEST
receiver on free ports beside the live stack, a fake heimdall, and headless
Chromium over DevTools with WebGL on the GPU. Python standard library only
(the fake heimdall needs numpy: run it with `/usr/bin/python3`). Write the
tests themselves in your job's scratch folder and import from here.

## Quick start

```bash
K=kraken_doa_v2/tools/pagetest
make -C kraken_doa_v2 kraken_doa                 # ONE build: ports come at run time
/usr/bin/python3 -I $K/selftest.py $SCRATCH/st --exe kraken_doa_v2/kraken_doa
# with a vector map, the moving-map check too:  --map <folder holding offline_maps/>
```

The self-test prints PASS / FAIL lines and the time of each step (about 17 s
in all) and stops everything it started. A test of your own:

```python
import sys; sys.path.insert(0, '<repo>/kraken_doa_v2/tools/pagetest')
import cdp
from stack import Stack

st = Stack(SCRATCH, exe='<repo>/kraken_doa_v2/kraken_doa', scene='my_scene.json',
           settings='my_settings.json').start()        # ~2 s: returns once the receiver listens
b = cdp.Browser(SCRATCH, 'j1')
try:
    p = b.page(w=1600, h=1000)                          # mobile=True, w=400, h=800 for a phone
    p.goto(st.url)
    assert p.wait("ws && ws.readyState === 1", 20)
    p.click('#some-control')                            # real mouse events
    p.shot('after')                                     # SCRATCH/shots/after.png
finally:
    b.close()
    st.stop()
```

## Files

| File | What |
|---|---|
| `stack.py` | `Stack(...).start()` / `.stop()` / `.restart_receiver()`, or `stack.py start / stop / info <scratch>`: the fake heimdall + the TEST receiver, a free port block, pid files, `stack.json` |
| `fake_heimdall.py` | 8091 MCHQ packets of a coherent array scene in real time (CW / AM / FM / NBFM / WBFM / band signals at given bearings, noise source flag, calibration stale flag, multipath, array errors; the scene file is re-read when it changes) and 8092 (status at 2 Hz, `set_frequency` followed); every command logged to `fh_cmds.jsonl` |
| `cdp.py` | `Browser` / `Page`: DevTools over a pipe (no port), real mouse / touch / key input, `ev` / `wait`, screenshots, downloads, tooltips, WebSocket frames and page errors collected |
| `selftest.py` | the kit's check and a worked example |
| `scenes/` | `uca_three.json` (a 5-element UCA, three signals at 60, 210, 300 degrees around 446 MHz) and `settings_uca.json` to go with it |

## Ports

`stack.py` takes a free block of 8 ports in 20000-27999 (base: web, +1 DoA
HTTP, +2 AI MCP, +3 heimdall data, +4 heimdall control, +5 web mapper,
+6 gpsd, +7 spare) and registers it in `~/.cache/kraken-pagetest-ports/` so
two jobs never take the same block; `st.ports` has them. The receiver gets
them as `KRAKEN_WEB_PORT`, `KRAKEN_DOA_HTTP_PORT`, `KRAKEN_AI_MCP_PORT`,
`KRAKEN_HEIMDALL_DATA_PORT`, `KRAKEN_HEIMDALL_CONTROL_PORT`, `KRAKEN_GPSD_PORT`
(`include/net_ports.hpp`), so one build serves every test and every
worker: no copy of the tree with moved constants, no clean build per port
block. A build without the overrides is refused (it would use the live
ports). The receiver itself refuses to start when one of these variables is
set to something that is not a port.

## Process safety

- The receiver runs as `<scratch>/run/<name>` (a link to the exe; ps shows
  that name). The default is `kdt_<4 hex>`; a name of your own must be at most 15
  characters and not `kraken_doa*` (run.sh's sweep kills those).
- Everything runs in its own session with a scratch `HOME` (the plugin
  sandbox hides `~/.claude`, so debug playback fails with the real one) and
  `/usr/bin` first on `PATH` (conda's python3 has no numpy).
- `stop()` signals only the pids it started, each after a look at its
  `/proc/<pid>/cmdline`. Never stop test processes by name or pattern: other
  jobs run receivers and browsers on this machine too.
- Wait on conditions (`p.wait(...)`, a process's pid), never a bare sleep;
  in a Bash call, cap one wait near 590 s (root `CLAUDE.md`).

## Why the GPU

Headless Chromium draws WebGL in SwiftShader on the CPU unless told
otherwise. Measured on this page in drive mode with the map moving
(MapLibre, 1600 x 1000), on the x86 dev machine (16 cores, RTX 3060):

| | frames/s | browser CPU | one DevTools round trip |
|---|---|---|---|
| SwiftShader (no flags) | 9 - 11 | 7 - 8 cores | 63 ms (p90 101 ms) |
| GPU (`cdp.GPU_FLAGS`, Vulkan) | 60 | 0.8 - 1.1 cores | 1 ms |

A still map and the 2D-canvas views (spectrum, waterfall, DoA) cost ~0.1
core either way. Several test browsers on SwiftShader saturate the machine
and slow every other job's timed runs.

`Browser` turns the GPU on unless `PAGETEST_GPU=0` (or `gpu=False`) and
prints a warning when WebGL still came up in SwiftShader (no GPU, another
machine): `b.renderer` says which. Screenshots from the GPU and SwiftShader
look the same but are not byte-identical: compare pixels with a tolerance,
or run with `PAGETEST_GPU=0` where a test needs exact bytes.

## Traps (each cost an earlier job a false result)

- **Touch taps:** the page shows a control's help when a touch is held 550 ms
  (`TIP_HOLD_MS`) and takes the click. `Page.tap` sends start and end back to
  back; on a loaded machine use the mouse.
- **Help text:** a hovered control's `title` moves to `data-tip`: read it with
  `Page.tip(sel)` (the page's `tipText`). A finder that matches by tip text
  finds the `?` help first (its tip names other controls).
- **Unknown paths** get the page itself with a 200: test a new route's body,
  not its status.
- **State across page loads:** the page keeps state in localStorage (map
  view, crash-guard strikes, `kraken_map_auto`): give each case its own
  `Browser` (a fresh profile) or clear the keys, and close the previous tab.
- **Map tile caches:** a stand-in map server must answer
  `cache-control: no-store`, or a later case draws an earlier case's tiles
  without a request. Count requests at `Fetch` interception, not
  `Network.requestWillBeSent` (it also fires for a redirect not followed).
  Vector tiles are 512 px: a 500 px drag often needs no new tile - drag by
  two steps of 450 px, and check requests really went out.
- **Downloads:** `Page.downloads_to(dir)`; a second file of the same name
  overwrites the first (watch size / mtime).
- **Certificate warnings** show only in the full Chromium:
  `Browser(..., full=True, cert_errors=False)`; pass them as a user does
  (`#details-button`, then `#proceed-link`).
- **Audio:** browsers are started with `--mute-audio` (the AudioContext still
  runs in real time); without it a test plays on the desk speakers.
- **node** on the dev machine is v12: no `?.` / `??` in tool scripts run by it.
