#!/usr/bin/env python3
"""The kit's self-test and a worked example (README.md):

    /usr/bin/python3 -I selftest.py <scratch> --exe <kraken_doa> [--map <folder with offline_maps/>]

Starts a stack (fake heimdall + the TEST receiver on a free port block),
opens the page in a GPU browser and checks: WebGL on the GPU, the page's
WebSocket up, spectrum data flowing from the fake heimdall, a real click
(the sidebar's Help tip), a screenshot. With --map (a folder holding an
offline_maps/ vector set, e.g. the Auckland fixture) also drive mode with the
map moving every frame: the frame rate and CPU the browser needs. Prints
PASS / FAIL lines and a time per step; exit 1 on a FAIL.
"""
import argparse, os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cdp
from stack import Stack

ap = argparse.ArgumentParser()
ap.add_argument('scratch')
ap.add_argument('--exe', required=True)
ap.add_argument('--map')
ap.add_argument('--no-gpu', action='store_true')
o = ap.parse_args()
os.makedirs(o.scratch, exist_ok=True)
fails = []
t_start = time.time()


def check(what, ok, detail=''):
    print('%s %s%s' % ('PASS' if ok else 'FAIL', what, ('  (%s)' % detail) if detail else ''), flush=True)
    if not ok:
        fails.append(what)


def step(what, t0):
    print('     %-34s %.1f s' % (what, time.time() - t0), flush=True)


def cpu_s(pid):
    """CPU seconds of pid and all its descendants"""
    kids, tot = {}, 0
    for p in os.listdir('/proc'):
        if p.isdigit():
            try:
                s = open('/proc/%s/stat' % p).read()
                f = s[s.rindex(')') + 2:].split()
                kids.setdefault(int(f[1]), []).append((int(p), int(f[11]) + int(f[12])))
            except (OSError, ValueError):
                pass
    todo, me = [pid], 0
    try:
        s = open('/proc/%d/stat' % pid).read()
        f = s[s.rindex(')') + 2:].split()
        me = int(f[11]) + int(f[12])
    except OSError:
        pass
    tot = me
    while todo:
        for c, t in kids.get(todo.pop(), []):
            tot += t
            todo.append(c)
    return tot / os.sysconf('SC_CLK_TCK')


t0 = time.time()
st = Stack(o.scratch, exe=o.exe, files=o.map, settings=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'scenes', 'settings_uca.json'))
st.start()
step('stack up (receiver listening)', t0)
print('     ports', st.ports, flush=True)
b = None
try:
    t0 = time.time()
    b = cdp.Browser(o.scratch, st.name + '-b', gpu=False if o.no_gpu else None)
    p = b.page(w=1600, h=1000)
    step('browser + tab', t0)
    check('WebGL renderer is a GPU', not b.gpu or 'SwiftShader' not in (b.renderer or 'SwiftShader'), b.renderer)

    t0 = time.time()
    p.goto(st.url)
    check('page WebSocket up', p.wait("typeof ws !== 'undefined' && ws && ws.readyState === 1", 30))
    step('page loaded + connected', t0)

    t0 = time.time()
    n0 = sum(1 for f in p.ws_rx if f[1] is None)
    ok = False
    end = time.time() + 30
    while time.time() < end and not ok:
        ok = sum(1 for f in p.ws_rx if f[1] is None) - n0 >= 20
        time.sleep(0.2)
    check('spectrum data flowing (20 binary frames)', ok, '%d binary frames' % (sum(1 for f in p.ws_rx if f[1] is None) - n0))
    step('data from the fake heimdall', t0)

    t0 = time.time()
    xy = p.xy('.help')
    check('a ? tip on screen', bool(xy))
    if xy:
        p.mouse(xy[0], xy[1])
        shown = p.wait("[...document.querySelectorAll('.help .tip')].some(t => t.getBoundingClientRect().width > 0 && getComputedStyle(t).visibility !== 'hidden' && getComputedStyle(t).display !== 'none')", 5)
        check('a real click opens it', shown)
    check('screenshot', os.path.getsize(p.shot('selftest_main')) > 10000)
    check('no page errors', not p.errors(), '; '.join(map(str, p.errors()[:3])))
    step('click + screenshot', t0)

    if o.map:
        t0 = time.time()
        p.goto(st.url + '#drive')
        ok = p.wait("typeof vec !== 'undefined' && vec.lib === 'ok' && vec.map && vec.map.loaded() && vec.map.areTilesLoaded()", 60)
        check('drive mode: the vector map drawn', ok, 'vec.lib=%s' % p.ev("typeof vec !== 'undefined' && vec.lib"))
        step('vector map up', t0)
        if ok:
            p.ev("window.__f=0;(function t(){window.__f++;requestAnimationFrame(t)})();"
                 "window.__k=0;(function mv(){window.__k++;const a=window.__k*0.002;"
                 "mapCenterOn(-36.85+0.01*Math.sin(a),174.76+0.01*Math.cos(a),14);requestAnimationFrame(mv)})(); 1")
            time.sleep(2)
            c0, f0, t1 = cpu_s(b.p.pid), p.ev('window.__f'), time.time()
            time.sleep(10)
            c1, f1, t2 = cpu_s(b.p.pid), p.ev('window.__f'), time.time()
            fps, cores = (f1 - f0) / (t2 - t1), (c1 - c0) / (t2 - t1)
            print('     moving map: %.0f fps, browser %.2f cores' % (fps, cores), flush=True)
            check('moving map at >= 30 fps', fps >= 30, '%.0f fps' % fps)
            p.shot('selftest_drive')
finally:
    if b:
        b.close()
    print('stack stopped' if st.stop() else 'STACK NOT STOPPED: see %s/stack.json' % o.scratch, flush=True)
print('%s  %d fails  %.0f s in all' % ('== done' if not fails else '== FAILED', len(fails), time.time() - t_start), flush=True)
sys.exit(1 if fails else 0)
