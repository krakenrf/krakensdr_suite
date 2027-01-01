# SPDX-License-Identifier: MIT
"""kraken_doa's page in headless Chromium, with real receivers behind it: no error from its first line on
(loaded, with each panel opened, and reloaded with it open), the operating modes on the rig's real
heimdall, journeys with real mouse events, and no command the receiver refuses.
run.py <group> ... runs only those groups."""
import glob
import json
import math
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'rig'))
import rig  # noqa: E402
import receiver  # noqa: E402
import cdp  # noqa: E402

KD = receiver.KD
VFOS = '0|50000.00,0,NBFM,0,15.00,0,0,OFF,,0,0,12500'
SETTINGS = {'frequency_mhz': 446.0, 'gain_db': 49.6, 'topology': 'UCA', 'array_radius_mm': 120, 'operating_mode': 'coherent',
            'decimators': VFOS}
SCENE = {'channels': 5, 'topology': 'uca', 'radius_m': 0.12, 'center_hz': 446e6, 'noise': 4.0, 'seed': 5,
         'signals': [{'f': 50000, 'az': 60, 'amp': 30, 'type': 'band', 'bw': 10000},
                     {'f': -250000, 'az': 210, 'amp': 30, 'type': 'cw'}]}
# the page has started, is connected and has its first answers
READY = "document.readyState === 'complete' && bhReady && lrReady && ws && ws.readyState === 1 && !!bhStatus && decimatorInfo.length > 0"
SHOWN = "(s => { const e = document.querySelector(s); if (!e) return false; const r = e.getBoundingClientRect(); return r.width > 0 && r.height > 0 && getComputedStyle(e).visibility !== 'hidden' })"


class Chrome:
    """a browser with a fresh profile, stopped with the rest at the end"""

    def __init__(self, run, name, **page):
        self.b = cdp.Browser(run, name)
        rig.running.append(self)
        self.p = self.b.page(**page)
        self.seen = 0

    def ask_stop(self):
        if self.b.p.poll() is None:
            self.b.p.terminate()

    def stop(self, sec=None):
        if self in rig.running:
            rig.running.remove(self)
        self.b.close()

    def check(self):
        if self.b.closed or self.b.p.poll() is not None:
            raise rig.Died('the browser ended by itself. The end of its log:\n' + rig.tail(self.b.log.name))

    def wait(self, js, what, sec=60):
        if not self.p.wait(js, sec):
            self.check()
            r.check() if (r := getattr(self, 'receiver', None)) else None
            raise AssertionError('waited %d s for %s; %s; the page\'s errors: %s' % (sec, what, self.stuck(), self.p.errors()[self.seen:][:3]))

    def stuck(self):
        """what a page that didn't get there is doing"""
        n = len(self.p.ws_rx)
        try:
            up = self.p.ev("[performance.now() | 0, ws && ws.readyState, document.visibilityState].join(' ')", timeout=10)
        except cdp.CdpError as e:
            return 'its main thread does not answer (%s), %d messages in 10 s' % (e, len(self.p.ws_rx) - n)
        try:
            return 'it runs (%s), screenshot %s' % (up, self.p.shot('stuck'))
        except cdp.CdpError as e:
            return 'it runs (%s), no screenshot: %s' % (up, e)

    def frames(self, n=30):
        """n more frames from the receiver drawn: what the page does with its data has run"""
        want = len(self.p.ws_rx) + n
        end = time.time() + 60
        while len(self.p.ws_rx) < want:
            self.check()
            if time.time() > end:
                raise AssertionError('waited 60 s for %d frames from the receiver' % n)
            time.sleep(0.05)
        self.p.ev("new Promise(f => requestAnimationFrame(() => requestAnimationFrame(f))).then(() => 1)")

    def new_errors(self):
        e = self.p.errors()
        out, self.seen = e[self.seen:], len(e)
        return [str(x)[:300] for x in out]

    def open(self, r, what='the page to start'):
        self.receiver = r
        self.p.goto(r.url)
        self.wait(READY, what)
        self.frames()

    def reload(self, what='the page to start again'):
        self.p.ev("window.__old = 1")
        self.p.cdp('Page.reload')
        self.wait("!window.__old && " + READY, what)
        self.frames()

    def choose(self, sel, value):
        """a <select>: its list is the browser's own window, so the choice is made as the browser reports it"""
        self.p.ev("(() => { const s = document.querySelector(%s); s.focus(); s.value = %s; "
                  "s.dispatchEvent(new Event('change', {bubbles: true})); return 1 })()" % (json.dumps(sel), json.dumps(value)))


def start(name, port, settings=SETTINGS, **kw):
    if 'heimdall' not in kw:
        kw.setdefault('scene', SCENE)
    return receiver.Receiver(os.path.join(OUT, name), 'kt_page_' + name, port, settings=settings, **kw).start()


def nothing_refused(what, r):
    r.check()
    check(what + ': no command of the page refused', not r.refused(), r.refused()[:3])


def commands():
    """every command the page can send is one the receiver has"""
    with open(os.path.join(KD, 'kraken_doa.html'), encoding='utf-8') as f:
        page = f.read()
    sent = set(re.findall(r"""\bsend(?!UI)\w*\(\s*[`'"]([A-Z][A-Z0-9_]*)[:`'"]""", page))
    sent |= {'UI:' + k for k in re.findall(r"""\bsendUI\(\s*[`'"]([A-Z][A-Z0-9_]*)""", page)}
    src = ''
    for f in glob.glob(os.path.join(KD, 'src', '**', '*.cpp'), recursive=True) + glob.glob(os.path.join(KD, 'include', '**', '*.hpp'), recursive=True):
        with open(f, encoding='utf-8', errors='replace') as g:
            src += g.read()
    known = set(re.findall(r'"((?:UI:)?[A-Z][A-Z0-9_]*):?"', src)) | {'UI'}    # ('UI:' + a variable)
    check('the page\'s commands found', len(sent) > 150, len(sent))
    check('the receiver has every command the page sends', not sent - known, sorted(sent - known))
    # the harness: a server whose new child still shares its port is not "another process" on it
    import socket, subprocess, stack
    with socket.socket() as srv:
        srv.bind(('127.0.0.1', PORT + 98))
        srv.listen()
        kid = subprocess.Popen(['sleep', '20'], pass_fds=[srv.fileno()])
        me = type('Me', (), {'pid': os.getpid(), 'poll': staticmethod(lambda: None)})
        try:
            stack.Stack._wait_listen(me, [PORT + 98], 3, 'server', os.devnull)
            err = ''
        except RuntimeError as e:
            err = str(e)
        kid.kill()
        kid.wait()
    check('a server is seen listening while a child shares its port', not err, err)


# --- loads and reloads -------------------------------------------------------------------------------

BRG = "bhShown()"
MAP = "document.body.classList.contains('rp-map')"


def panel_map(c):
    if not c.p.ev("rpOpen()"):
        c.p.click('#map-btn')
        c.wait("rpOpen()", 'the right pane to open')
    c.p.click('#rp-tab-map')


def panel_doa(c):
    if not c.p.ev("rpOpen()"):
        c.p.click('#map-btn')
        c.wait("rpOpen()", 'the right pane to open')
    c.p.click('#rp-tab-doa')


def panel_brg(c):
    if not c.p.ev(BRG):
        c.p.click('#rail-brg')


def panel_both(c):
    panel_map(c)
    c.wait(MAP, 'the map')
    c.p.click('#rp-tab-both')


def loads(port):
    """each panel opened by clicks, then the page reloaded with it open"""
    r = start('loads', port)
    for name, steps, state in (
            ('a fresh profile', (), 'true'),
            ('the DoA display', (panel_doa,), "rpOpen() && !%s" % MAP),
            ('the map', (panel_map,), "rpOpen() && " + MAP),
            ('the map and the DoA display', (panel_both,), "rpOpen() && mapState.tab === 'both'"),
            ('the Timeline', (panel_brg,), BRG),
            ('the map and the Timeline', (panel_map, panel_brg), "%s && %s" % (MAP, BRG)),
            ('the decoders', (lambda c: c.p.click('#rail-dec'),), "infoOpen('dec')")):
        c = Chrome(r.run, 'load%d' % len(os.listdir(r.run)))
        c.open(r)
        for s in steps:
            s(c)
        c.wait(state, name + ' to open')
        c.frames()
        e = c.new_errors()
        check('%s: no error' % name, not e, e)
        c.reload()
        c.wait(state, name + ' to be open after the reload')
        c.frames()
        e = c.new_errors()
        check('%s, reloaded: still open, no error' % name, not e, e)
        c.stop()
    nothing_refused('loads', r)


def phone(port):
    r = start('phone', port)
    c = Chrome(r.run, 'phone', w=400, h=800, mobile=True)
    c.open(r)
    e = c.new_errors()
    check('phone: no error', not e, e)
    c.p.ev("toggleSidebar(true)")
    c.wait(SHOWN + "('.sb-section[data-sb=\"vfos\"]')", 'the drawer')
    wide = c.p.ev("document.documentElement.scrollWidth - innerWidth")
    check('phone: nothing wider than the screen', wide <= 0, wide)
    c.p.ev("toggleSidebar(false); mapToggle(true); 1")
    c.wait("rpOpen() && " + MAP, 'the map')
    c.frames()
    c.reload()
    e = c.new_errors()
    check('phone: reloaded after the map: no error', not e, e)
    c.p.size(800, 400, True, 1, True)
    c.frames()
    e = c.new_errors()
    check('phone: turned on its side: no error', not e, e)
    c.stop()
    nothing_refused('phone', r)


# --- the location source Phone: the browser's GPS and compass, simulated -------------------------------

AKL = (-36.85, 174.76, 20.35)   # Auckland: magnetic north lies 20.35 degrees east of true north (WMM2025, 2027)


def turn_phone(p, alpha, beta=0, gamma=0, sensor='absolute-orientation'):
    """the phone's attitude as Android's sensor reports it: degrees, against magnetic north"""
    a, b, g = (math.radians(v) / 2 for v in (alpha, beta, gamma))
    ca, sa, cb, sb, cg, sg = math.cos(a), math.sin(a), math.cos(b), math.sin(b), math.cos(g), math.sin(g)
    q = {'x': ca * sb * cg - sa * cb * sg, 'y': ca * cb * sg + sa * sb * cg,
         'z': ca * sb * sg + sa * cb * cg, 'w': ca * cb * cg - sa * sb * sg}   # Rz(alpha) Rx(beta) Ry(gamma)
    p.cdp('Emulation.setSensorOverrideReadings', type=sensor, reading={'quaternion': q})


def gyro(port):
    """Sensor: GPS + gyroscope - a phone in its mount, 80 degrees tilted, in a car: driven east, then a turn"""
    r = start('gyro', port)
    w = r.client()
    c = Chrome(r.run, 'gyro', w=400, h=800, mobile=True)
    c.b.send('Browser.grantPermissions', permissions=['geolocation', 'sensors'])
    p, rel = c.p, 'relative-orientation'
    p.cdp('Emulation.setSensorOverrideEnabled', enabled=True, type=rel)
    turn_phone(p, 200, 80, 0, rel)
    c.open(r)
    c.choose('#location-source', 'mobile')
    c.choose('#phone-use', 'gyro')
    st = lambda: w.status().get('station', {})
    is_at = lambda h, tol=3: st().get('heading_source') == 'Compass' and abs((st()['heading'] - h + 540) % 360 - 180) <= tol
    where = {'n': 0}

    def go(cond, sec, alpha, what, course=90, speed=12, tilt=80):
        """the car goes on, a GPS fix every half second, the phone at alpha, until cond"""
        end = time.time() + sec
        while not cond():
            if time.time() > end:
                c.check()
                raise AssertionError('waited %d s for %s: %s %s' % (sec, what, st(), p.ev("JSON.stringify([phGy.off, phGy.hist.length, phLast, phHdgWhy])")))
            where['n'] += 1
            p.cdp('Emulation.setGeolocationOverride', latitude=AKL[0], longitude=AKL[1] + where['n'] * 7e-5, accuracy=5,
                  **({} if course is None else {'heading': course, 'speed': speed}))
            for k in range(5):
                turn_phone(p, alpha + 0.3 * (k % 2), tilt, 0, rel)
                time.sleep(0.1)
    go(lambda: w.json.get('phone_pos', {}).get('state') == 'ok' and st()['heading_source'] == 'GPS', 20, 200, 'the GPS course, before the gyroscope knows its heading')
    check('GPS + gyroscope: the GPS course until the heading is learned', True)
    go(lambda: is_at(90), 25, 200, 'the heading learned, driving east')
    check('the heading learned, whatever way the phone is mounted', w.json['phone_pos']['use'] == 'gyro', st())
    t0 = time.time()
    turn_phone(p, 155, 80, 0, rel)
    w.wait(lambda: is_at(135), 5, 'the turn, 45 degrees clockwise')
    check('a turn is followed with no new GPS fix', time.time() - t0 < 2.5, time.time() - t0)
    go(lambda: st().get('heading_source') == 'GPS', 10, 155, 'the GPS course again', course=135, tilt=20)
    check('taken out of its mount: the GPS course at once', True)
    e = c.new_errors()
    check('gyroscope: no error', not e, e)
    # a device whose angles are the compass': no gyroscope
    p.ev("window.dispatchEvent(new DeviceOrientationEvent('deviceorientation', {alpha: 1, beta: 2, gamma: 3, absolute: true})); 1")
    check('angles made with the compass are not a gyroscope', p.ev("(g => { phOnHdg({type: 'deviceorientation', absolute: true, alpha: 77, beta: 2, gamma: 3}); return g === phGy.t })(phGy.t)"))
    c.stop()
    nothing_refused('gyro', r)


def sensors(port):
    r = start('sensors', port)
    w = r.client()
    c = Chrome(r.run, 'sensors', w=400, h=800, mobile=True)
    c.b.send('Browser.grantPermissions', permissions=['geolocation', 'sensors'])
    p = c.p
    # (headless Chromium refuses the screen lock)
    p.on_new_document("window.awake = 0; WakeLock.prototype.request = async () => { awake++; return {release: async () => { awake-- }} }")
    p.cdp('Emulation.setGeolocationOverride', latitude=AKL[0], longitude=AKL[1], accuracy=5)
    p.cdp('Emulation.setSensorOverrideEnabled', enabled=True, type='absolute-orientation')
    turn_phone(p, 270)
    c.open(r)
    p.ev("toggleSidebar(true); (h => { if (h.parentElement.classList.contains('collapsed')) h.click() })(document.querySelector('[data-sb=\"station\"] .sb-header')); 1")
    st = lambda: w.status().get('station', {})
    phone = lambda: w.json.get('phone_pos', {})
    near = lambda a, b, tol=1.0: abs((a - b + 540) % 360 - 180) <= tol
    says = lambda sel, text: c.wait("document.querySelector(%s).textContent === %s" % (json.dumps(sel), json.dumps(text)), text)

    c.choose('#location-source', 'mobile')
    says('#phone-pos-st', 'Position \u00b15 m')
    w.wait(lambda: near(st().get('lat', 0), AKL[0], 1e-6) and st()['heading_source'] == 'None', 10, 'the GPS alone: a position, no heading')
    check('Phone chosen: the position is the phone\'s, its compass not used', phone()['use'] == 'gps' and phone()['cmp'] == 'none', phone())

    check('the receiver\'s own GPS is not shown with it', not p.shown('#gps-sec'))

    c.choose('#phone-use', 'both')
    w.wait(lambda: st().get('heading_source') == 'Compass', 10, 'the compass heading')
    check('GPS + compass: the heading is from true north', near(st()['heading'], 90 + AKL[2]) and near(st()['lat'], AKL[0], 1e-6), st())
    says('#phone-hdg-st', 'Heading 110\u00b0 (true north)')
    turn_phone(p, 0, 90, 0)
    w.wait(lambda: near(st()['heading'], AKL[2]), 10, 'the phone upright, facing magnetic north')
    turn_phone(p, 0.5)
    w.wait(lambda: near(st()['heading'], AKL[2] - 0.5, 0.4), 10, 'the phone laid flat: the same direction')
    check('the phone upright and flat: the same heading', True)

    # its GPS isn't used any more: where the station is comes from the page
    c.choose('#phone-use', 'compass')
    says('#phone-pos-st', 'Enter the position below')
    check('Compass alone: no position until one is entered', st()['lat'] == 0 or w.wait(lambda: st()['lat'] == 0, 10, 'no position'), st())
    check('its position can be entered, not its heading', p.shown('#static-lat') and p.shown('#static-lon') and not p.shown('#static-heading'))
    p.ev("mapToggle(false); 1")
    for sel, v in (('#static-lat', '51.5'), ('#static-lon', '-0.12')):
        p.ev("(e => { e.value = %s; e.dispatchEvent(new Event('change', {bubbles: true})); return 1 })(document.querySelector(%s))" % (json.dumps(v), json.dumps(sel)))
    turn_phone(p, 180)
    w.wait(lambda: near(st()['lat'], 51.5, 1e-6) and st()['heading_source'] == 'Compass' and near(st()['heading'], 181, 2), 10,
           'London, turned south (declination 1 degree)')
    says('#phone-pos-st', '')
    w.wait(lambda: w.json.get('brg_hist', {}).get('gate', {}).get('why') == 'fixed', 15, 'the station is a fixed one: bearings by time')
    check('Compass alone: at the entered position, turned by the phone, a fixed station', True)
    on = p.wait('awake === 1', 5)
    p.click('#phone-feed-cb')
    off = p.wait('awake === 0', 5)
    p.click('#phone-feed-cb')
    check('the screen is kept awake while the phone is used, not after', on and off and p.wait('awake === 1', 5), [on, off, p.ev('awake')])
    w.wait(lambda: phone().get('cmp') == 'ok', 10, 'the phone, switched on again')
    e = c.new_errors()
    check('phone: no error', not e, e)

    # a second page, on a PC
    d = Chrome(r.run, 'sensors_pc')
    d.p.on_new_document("localStorage.setItem('kraken_map_on', '1')")
    d.open(r)
    d.wait("document.querySelector('#phone-pos-st').textContent === 'Another device gives the heading'", 'the PC to say who gives the heading')
    d.p.ev("mapToggle(true); 1")
    d.wait("rpOpen() && " + MAP + " && mapStationPos() && Math.abs(mapStationPos()[0] - 51.5) < 1e-4", 'the station on the map')
    d.p.ev("mapSelectObj('st'); mapObjDrag = {kind: 'st', x0: 0, y0: 0, dx: 0, dy: 0}; const s = stScreen(); mapObjDragMove(s[0] + 40, s[1]); mapObjDragEnd(mapObjDrag); mapObjDrag = null; 1")
    w.wait(lambda: abs(st()['lon'] + 0.12) > 1e-6, 10, 'the station moved')
    check('Compass alone: the station is moved on the map and still turns', st()['source'] == 'mobile' and st()['heading_source'] == 'Compass', st())
    w.send('PHONE_USE:north')
    w.send('PHONE_HDG:{"page":"abcdefgh1234","mag":10}')
    turn_phone(p, 90)
    w.wait(lambda: near(st()['heading'], 271, 2), 10, 'the phone turned west')
    check('a heading from a page that isn\'t the one, and an unknown choice: not taken', phone()['use'] == 'compass', phone())

    # reloaded, it goes on by itself; closed, the station stays and has no heading
    d.reload()
    c.reload()
    turn_phone(p, 200)
    w.wait(lambda: st().get('heading_source') == 'Compass' and near(st()['heading'], 161, 2), 15, 'the phone, its page loaded again')
    e = c.new_errors() + d.new_errors()
    check('both pages loaded again: no error', not e, e)
    c.stop()
    w.wait(lambda: phone().get('feeder') == '' and st()['heading_source'] == 'None', 10, 'the phone gone')
    check('the phone\'s page closed: the station stays, without a heading', near(st()['lat'], 51.5, 0.1), st())
    d.wait("document.querySelector('#phone-pos-st').textContent === 'No device gives the heading'", 'the PC to say so')

    # what the page makes of the sensors: an iPhone's own heading, a phone on its side, face down
    ev = lambda js: d.p.ev(js)
    check('an iPhone\'s heading, upright and on its side', ev("[phHdgOf({webkitCompassHeading: 350, webkitCompassAccuracy: 10}, 0), "
          "phHdgOf({webkitCompassHeading: 350, webkitCompassAccuracy: 10}, 90), phHdgOf({webkitCompassHeading: 350, webkitCompassAccuracy: -1}, 0)]") == [350, 80, None])
    check('Android on its side', near(ev("phHdgOf({type: 'deviceorientationabsolute', alpha: 90, beta: 0, gamma: -80}, 90)"), 0) and
          near(ev("phHdgOf({type: 'deviceorientationabsolute', alpha: 0, beta: 0, gamma: 0}, 270)"), 270))
    check('angles against nothing are no heading', ev("phHdgOf({type: 'deviceorientation', absolute: false, alpha: 10, beta: 0, gamma: 0}, 0)") is None)
    # Safari: the compass only after a press
    d.p.ev("window.asked = 0; DeviceOrientationEvent.requestPermission = () => ++asked < 2 ? Promise.reject(new Error('needs a press')) : Promise.resolve('granted'); "
           "phSwitch(true); 1")
    d.wait(SHOWN + "('#phone-hdg-ask')", 'the button that asks for the compass')
    d.p.click('#phone-hdg-ask')
    d.wait("asked === 2 && !(%s('#phone-hdg-ask'))" % SHOWN, 'the compass allowed')
    d.wait("document.querySelector('#phone-hdg-st').textContent === 'This device has no compass'", 'a PC without a compass to say so')
    e = d.new_errors()
    check('Safari\'s question, a device without a compass: said, no error', not e, e)
    d.choose('#location-source', 'gps')
    check('the receiver\'s GPS chosen: shown again', d.p.shown('#gps-sec') and not d.p.shown('#phone-pos-fields'))
    d.stop()
    check('the refused choice is the only refusal', [x for x in r.refused() if 'PHONE_USE:north' not in x and 'phone use' not in x] == [], r.refused())
    log = r.log_text()
    check('no position of the phone in the log', '36.85' not in log and '174.76' not in log)
    w.close()
    r.stop()
    gyro(port)   # (on the same ports)


# --- the operating modes, on the real heimdall -------------------------------------------------------

def modes(port):
    h = rig.Heimdall(rig.build(OUT), os.path.join(OUT, 'modes', 'heimdall'), port + 8).start()
    h.do('set_stability_delay', delay_ms=200)
    r = start('modes', port, heimdall=h)
    c = Chrome(r.run, 'modes')
    c.open(r)
    ws = r.client()
    for mode, page, state in (
            ('independent', "opMode === 'independent'", lambda s: s['operating_mode'] == 'independent'),
            ('wideband', "opMode === 'wideband'", lambda s: s['operating_mode'] == 'wideband'),
            ('sweep', "opMode === 'sweep'", lambda s: s['operating_mode'] == 'sweep'),
            ('educational', "opMode === 'coherent' && document.body.classList.contains('mode-edu')", rig.calibrated),
            ('coherent', "opMode === 'coherent' && !document.body.classList.contains('mode-edu')", rig.calibrated)):
        c.wait("!document.querySelector('#opmode option[value=%s]').disabled" % mode, 'the choice "%s"' % mode)
        c.choose('#opmode', mode)
        h.wait(state, 90, 'heimdall in ' + mode)
        c.wait(page, 'the page in ' + mode)
        c.frames()
        e = c.new_errors()
        check('%s: the page follows, no error' % mode, not e, e)
        c.reload()
        c.wait(page, 'the reloaded page in ' + mode)
        c.wait("document.getElementById('opmode').value === '%s'" % mode, 'the mode selector to say ' + mode)
        c.frames()
        e = c.new_errors()
        check('%s, reloaded: no error' % mode, not e, e)
        if mode == 'sweep':   # (no audio or bearings here: what comes over UDP is the sweep's frames)
            c.p.ev("rtcChoose('webrtc'); 1")
            c.wait("rtc.state === 'on'", 'UDP in sweep mode', 20)
            c.p.ev('window.g0 = rtc.got; 1')
            time.sleep(3)
            check('sweep, WebRTC chosen: a quick sweep comes over UDP', c.p.ev('rtc.got - g0') >= 40, c.p.ev('rtc.got - g0'))
            c.p.ev("rtcChoose('tcp'); 1")
    ws.wait(lambda: ws.status().get('phase_state') == 4, 60, 'the calibrated state')
    check('back in coherent mode: bearings come', len(ws.bearings(0, 3)[0]) == 3)
    c.stop()
    nothing_refused('modes', r)


# --- journeys ----------------------------------------------------------------------------------------

def journeys(port):
    r = start('clicks', port)
    c = Chrome(r.run, 'clicks')
    c.open(r)
    ws = r.client()
    p = c.p

    def vfos():
        return ws.json.get('decimator_info') or []

    def vfo(cond, what):
        """until the receiver's list says so (asked for: single changes are told in other messages)"""
        end = time.time() + 20
        while time.time() < end:
            ws.send('GET_DECIMATOR_INFO')
            try:
                return ws.wait(lambda: vfos() and cond(vfos()), 0.5, what)
            except AssertionError:
                r.check()
        raise AssertionError('waited 20 s for %s; the VFOs: %s' % (what, vfos()))

    def on_air(mhz):
        """the fake heimdall takes seconds to make its signals for a new frequency, and streams the old one till then"""
        end = time.time() + 90
        while True:
            with open(os.path.join(r.run, 'run', 'fh.log')) as f:
                built = re.findall(r'^scene built.*centre ([0-9.]+) MHz', f.read(), re.M)
            if built and float(built[-1]) == mhz:
                break
            r.check()
            if time.time() > end:
                raise AssertionError('waited 90 s for the fake heimdall at %g MHz: %s' % (mhz, built))
            time.sleep(0.1)
        c.frames()
        c.wait("currentCenterFreq === %g" % mhz, 'the page at %g MHz' % mhz)

    # tune: the upper half of the 1 MHz digit (the page shows 100 MHz until the first spectrum comes)
    c.wait("currentCenterFreq === 446", 'the receiver\'s frequency on the page')
    x, y, hgt = p.ev("(() => { const b = document.querySelector('.freq-digit[data-pos=\"3\"]').getBoundingClientRect(); return [b.left + b.width / 2, b.top, b.height] })()")
    p.mouse(x, y + hgt * 0.25)
    ws.wait(lambda: ws.settings.get('FREQ', '').startswith('447'), 20, 'the receiver at 447 MHz')
    with open(os.path.join(r.run, 'run', 'fh_cmds.jsonl')) as f:
        got = [x for x in f if 'set_frequency' in x and '447000000' in x]
    check('a click on a digit tunes the receiver', got)
    on_air(447)
    p.mouse(x, y + hgt * 0.75)
    ws.wait(lambda: ws.settings.get('FREQ', '').startswith('446'), 20, 'the receiver back at 446 MHz')
    on_air(446)

    # a second VFO, and away with it
    p.click('.sb-section[data-sb="vfos"] .btn.primary')
    vfo(lambda v: len(v) == 2, 'a second VFO')
    new = max(v['id'] for v in vfos())
    c.wait("document.querySelectorAll('#decimator-list .dec-item').length === 2", 'its card')
    check('+ Add VFO adds one', True)
    p.click('#decimator-list .dec-item:has(#dec-demod-%d) .dec-x' % new)
    vfo(lambda v: len(v) == 1 and v[0]['id'] != new, 'the VFO to go')
    c.wait("document.querySelectorAll('#decimator-list .dec-item').length === 1", 'its card to go')
    check('its x removes it', True)

    # demodulator, bandwidth, frequency
    v = vfos()[0]['id']
    c.choose('#dec-demod-%d' % v, 'AM')
    vfo(lambda v: v[0]['demod_mode'] == 'AM', 'AM')
    c.wait("document.getElementById('dec-demod-%d').value === 'AM'" % v, 'the card to say AM')
    p.fill('#dec-bw-%d' % v, '25', enter=True)
    vfo(lambda v: v[0]['bandwidth_hz'] == 25000, '25 kHz')
    p.click('#dec-freq-ed-%d' % v)
    p.fill('#dec-actual-freq-%d' % v, '445.75', enter=True)
    vfo(lambda v: abs(v[0]['freq_offset_hz'] + 250000) < 1, 'the VFO at 445.75 MHz')
    check('demodulator, bandwidth and frequency of a VFO', True)
    e = c.new_errors()
    check('tuning and VFOs: no error', not e, e)

    # a saved frequency
    p.click('#decimator-list .dec-item [onclick^="sfNewFromVfo"]')
    c.wait(SHOWN + "('#sf-dlg')", 'the editor')
    check('Save opens the editor with the VFO\'s frequency', p.ev("document.getElementById('sf-f-mhz').value").startswith('445.75'),
          p.ev("document.getElementById('sf-f-mhz').value"))
    p.fill('#sf-f-name', 'KT <b>one</b>')
    p.click('#sf-save')
    row = "[...document.querySelectorAll('#sf-list .sf-row')].some(e => +e.dataset.hz === 445750000 && e.textContent.includes('KT <b>one</b>'))"
    c.wait(row, 'the saved frequency in the list')
    ws.close()
    r.restart()
    c.wait("ws && ws.readyState === 1", 'the page to connect again')
    c.reload()
    c.wait(row, 'the saved frequency after a restart')
    ws = r.client()
    vfo(len, 'the VFOs')
    check('a saved frequency and the VFO are there after a restart', vfos()[0]['demod_mode'] == 'AM' and vfos()[0]['bandwidth_hz'] == 25000 and
          abs(vfos()[0]['freq_offset_hz'] + 250000) < 1, vfos())
    v = vfos()[0]['id']
    p.click('#dec-freq-ed-%d' % v)
    p.fill('#dec-actual-freq-%d' % v, '446.1', enter=True)
    vfo(lambda v: abs(v[0]['freq_offset_hz'] - 100000) < 1, 'the VFO at 446.1 MHz')
    p.click('#sf-list .sf-row')
    vfo(lambda v: abs(v[0]['freq_offset_hz'] + 250000) < 1, 'the VFO on the saved frequency')
    check('a click on a saved frequency tunes the VFO to it', True)
    e = c.new_errors()
    check('saved frequencies: no error', not e, e)

    # every box of the sidebar
    keys = p.ev("[...document.querySelectorAll('.sb-section[data-sb]')].filter(s => s.getClientRects().length).map(s => s.dataset.sb)")
    bad = []
    for k in keys:
        s = '.sb-section[data-sb="%s"]' % k
        for _ in range(2):          # (once to the other state, once back)
            was = p.ev("document.querySelector('%s').classList.contains('collapsed')" % s)
            p.click(s + ' .sb-header .sb-title')
            if not p.wait("document.querySelector('%s').classList.contains('collapsed') === %s && (%s || %s('%s .sb-content'))" % (
                    s, 'false' if was else 'true', 'false' if was else 'true', SHOWN, s), 10):
                bad.append(k)
    c.frames()
    e = c.new_errors()
    check('every box of the sidebar opens and closes', len(keys) >= 12 and not bad, (keys, bad))
    check('sidebar: no error', not e, e)
    c.stop()
    nothing_refused('journeys', r)


def early(port):
    """before heimdall has sent anything the page doesn't know the frequency: a click on its digits tunes nothing"""
    r = start('early', port, heimdall=False)
    c = Chrome(r.run, 'early')
    c.p.goto(r.url)
    c.wait(READY, 'the page to start')
    c.p.ev("window.sent = []; { const s = ws.send.bind(ws); ws.send = m => { sent.push(String(m)); s(m); }; } 1")
    x, y = c.p.xy('.freq-digit[data-pos="3"]')
    c.p.mouse(x, y - 8)
    sent = [m for m in json.loads(c.p.ev('JSON.stringify(sent)')) if 'FREQ' in m]
    check('no tuning by the digits before the first spectrum', not sent, sent)
    c.stop()


def saving(port):
    """load saving at its last level: the top bar says so, the switch in the sidebar ends it"""
    r = start('saving', port, settings=dict(SETTINGS, bin_doa=True, load_save=True), env={'KRAKEN_DOA_LOAD_LEVEL': '3'})
    c = Chrome(r.run, 'saving')
    c.open(r)
    p, says = c.p, "document.getElementById('hw-stats').innerText.includes('Saving load')"
    c.wait(says, 'the top bar to say it')
    c.wait("document.body.innerText.includes(\"Paused: the computer can't keep up\")", 'the reason at the bearing spectrum')
    check('load saving: the switch is on', p.ev("document.getElementById('load-save').checked") is True)
    p.ev("document.getElementById('load-save').scrollIntoView({block: 'center'}); 1")
    p.shot('saving.png')
    p.click('#load-save')
    c.wait('!' + says, 'the top bar without it')
    c.frames()
    check('load saving: switched off by a click, it stays off', p.ev("document.getElementById('load-save').checked") is False)
    c.reload()
    c.wait("document.getElementById('hw-stats').innerText.includes('CPU')", 'the computer\'s figures')
    check('and after a reload', p.ev("document.getElementById('load-save').checked") is False and not p.ev(says))
    e = c.new_errors()
    check('load saving: no error', not e, e)
    c.stop()
    nothing_refused('load saving', r)


def colours(port):
    """the bearing spectrum: the page asks for its colours until the receiver's answer - a state the receiver
    tells every page just before that is no answer (the page never asked, and stayed without colours)"""
    r = start('colours', port, settings=dict(SETTINGS, bin_doa=True))
    c = Chrome(r.run, 'colours')
    c.open(r)
    p, runs = c.p, "document.getElementById('bin-doa-status').textContent.startsWith('Running')"
    c.wait(runs, 'the bearing spectrum to run')
    # as a new connection: the receiver doesn't know the page yet, and says so to every page
    p.ev("ws.send('BIN_DOA_VIEW:0'); 1")
    c.wait("document.getElementById('bin-doa-status').textContent.includes('no page shows the spectrum')", 'the receiver to stop it')
    p.ev("binDoaHello(true); binDoaOnState({on: true, state: 'idle', reason: 'no page shows the spectrum'}); 1")
    check('the bearing spectrum starts although a state for every page came first', p.wait(runs, 20),
          p.ev("document.getElementById('bin-doa-status').textContent"))
    p.ev("{ window.asked = 0; const s = ws.send.bind(ws); ws.send = m => { if (String(m).startsWith('BIN_DOA_VIEW')) asked++; s(m); }; } 1")
    time.sleep(4)
    check('and once answered the page asks no more', p.ev('asked') == 0, p.ev('asked'))
    e = c.new_errors()
    check('bearing spectrum: no error', not e, e)
    c.stop()
    nothing_refused('colours', r)


def udp(port):
    """the live data over WebRTC: chosen in Setup Settings, what goes over which way, back to TCP when UDP
    stops or it is switched off, and on again by itself"""
    r = start('udp', port, settings=dict(SETTINGS, bin_doa=True, beamforming=True, squelch=False))
    c = Chrome(r.run, 'udp')
    c.open(r)
    p = c.p
    # every binary message by its type and its way
    p.ev("""{ window.way = {}; const d = rtc.deliver, note = (w, b) => { if (typeof b !== 'string') { const k = w + new DataView(b).getUint32(0, true); way[k] = (way[k] || 0) + 1; } };
              ws.onmessage = e => { note('tcp', e.data); d(e); }; rtc.deliver = e => { note('udp', e.data); d(e); }; } 1""")

    def ways(sec=3):
        p.ev('window.way = {}; 1')
        time.sleep(sec)
        return p.ev('way')
    live = ('7', '1', '3', '9')   # spectrum, audio, bearings, their colours
    w = ways()
    check('TCP at first: all of it over the WebSocket', all(w.get('tcp' + t, 0) > 5 for t in live) and not any(k.startswith('udp') for k in w), w)
    p.click('#settings-btn')
    p.click('.set-tabs [data-t="net"]')
    c.choose('#set-rtc', 'webrtc')
    c.wait("rtc.state === 'on'", 'the UDP connection (%s)' % p.ev("document.getElementById('set-rtc-msg').textContent"), 20)
    w = ways()
    check('WebRTC chosen: spectrum, audio, bearings and colours over UDP, none over TCP',
          all(w.get('udp' + t, 0) > 5 for t in live) and not any('tcp' + t in w for t in live), w)
    check('spectrum and audio come at their rates', w.get('udp7', 0) >= 45 and w.get('udp1', 0) >= 65, w)
    check('it says so', 'Streaming over UDP' in p.ev("document.getElementById('set-rtc-msg').textContent"), p.ev("document.getElementById('set-rtc-msg').textContent"))
    print('packets', p.ev('[rtc.got, rtc.lost]'), 'inflated in order; audio floor', p.ev('audioEngine.base'))
    # the packets carry no priority mark: libjuice's own (AF11) is WiFi's "background", behind everything else
    import subprocess
    if sys.platform == 'linux':
        o = subprocess.run(['ss', '-uanpe', '--tos', 'sport = :%d' % r.ports['web']], capture_output=True, text=True).stdout
        if 'tos:' in o:
            check('UDP goes out at normal priority', ' tos:0 ' in o and 'tclass:0 ' in o, o[-160:])
    # the computer's line at the top right: the network rate, about the 20 - 80 kB/s these streams make
    net = "parseFloat((document.getElementById('hw-stats').textContent.split('Net')[1] || '').replace('≤', ''))"
    time.sleep(5)
    check('the network rate counts what comes over UDP', 15 < (p.ev(net) or 0) < 150, p.ev("document.getElementById('hw-stats').textContent"))
    p.ev('window.l0 = rtc.lost; rtc.last.live = (rtc.last.live - 5) & 0xffff; 1')   # (as if 5 had not come)
    tot = "document.getElementById('set-rtc-total').textContent"
    check('lost packets: the total and its share',
          p.wait("rtc.lost - l0 >= 5 && /^Lost: [1-9][0-9,]* .[0-9]+[.][0-9][0-9] %. of [0-9,]+ packets$/.test(" + tot + ")", 5), p.ev(tot))
    p.ev('rtc.pc.close(); rtc.retryMs = 3000; 1')   # (as if UDP broke: nothing tells this side)
    c.wait("rtc.state === 'failed'", 'the page to notice', 10)
    w = ways()
    check('UDP gone: everything over TCP again', all(w.get('tcp' + t, 0) > 5 for t in live) and not any('udp' + t in w for t in live), w)
    c.wait("rtc.state === 'on'", 'the next try to connect', 30)
    c.choose('#set-rtc', 'tcp')
    w = ways()
    check('TCP chosen: everything over TCP', all(w.get('tcp' + t, 0) > 5 for t in live) and not any(k.startswith('udp') for k in w), w)
    c.choose('#set-rtc', 'webrtc')
    c.reload()
    c.wait("rtc.state === 'on'", 'UDP again after a reload', 20)
    r.restart()
    c.wait("ws && ws.readyState === 1 && rtc.state === 'on'", 'UDP again after the receiver restarted', 60)
    # the page's channels can open before the receiver has seen all of them (an opening message lost on the way):
    # its RTC_ON then comes first
    p.ev("""{ const s = rtcSend; window.keepSend = s; rtcSend = m => { if (m.startsWith('RTC_ON:')) return; s(m); if (m.startsWith('RTC_OFFER:')) s('RTC_ON:' + rtc.id); }; } 1""")
    c.choose('#set-rtc', 'tcp')
    c.choose('#set-rtc', 'webrtc')
    c.wait("rtc.state === 'on'", 'UDP with an early RTC_ON', 20)
    p.ev('window.g0 = rtc.got; 1')
    time.sleep(2)
    check('RTC_ON before the channels are open here: it still switches', p.ev('rtc.got - g0') > 60, p.ev('rtc.got - g0'))
    # an answer stuck behind a slow link's queue: a new connection, once, and it comes at once there
    p.ev("{ const f = rtcOnMsg, s = ws; rtcOnMsg = m => { if (ws !== s) { rtcOnMsg = f; f(m); } }; window.ws0 = ws; } 1")
    c.choose('#set-rtc', 'tcp')
    c.choose('#set-rtc', 'webrtc')
    c.wait("rtc.state === 'on'", 'UDP on a new connection', 20)
    check('no answer for 4 s: connected again, and UDP came up', p.ev('ws !== ws0'))
    # UDP that can't get through: the answer names a port nobody listens on
    p.ev("""{ rtcSend = keepSend; const f = rtcOnMsg; rtcOnMsg = m => { if (m.answer) { m.answer = m.answer.replaceAll(' ' + m.port + ' typ', ' 9 typ'); m.port = 9; } return f(m); }; } 1""")
    c.choose('#set-rtc', 'tcp')
    c.choose('#set-rtc', 'webrtc')
    p.ev("{ window.n7 = 0; const d = rtc.deliver; rtc.deliver = e => { if (typeof e.data !== 'string' && new DataView(e.data).getUint32(0, true) === 7) n7++; d(e); }; } 1")
    c.wait("rtc.state === 'failed'", 'the page to give up', 20)
    t = p.ev("document.getElementById('set-rtc-msg').textContent")
    check('UDP blocked: said, with TCP in use and the next try', "can't be reached - using TCP, next try in" in t, t)
    check('and the spectrum went on over TCP meanwhile', p.ev('n7') > 150, p.ev('n7'))
    e = c.new_errors()
    check('WebRTC: no error', not [x for x in e if 'WebSocket' not in str(x)], e)
    c.stop()
    nothing_refused('udp', r)


def beam(port):
    """the beam's angle in the sidebar and the one typed there are bearings as the DoA plots show them"""
    r = start('beam', port, settings=dict(SETTINGS, beamforming=True, doa_enabled=True))
    c = Chrome(r.run, 'beam')
    c.open(r)
    p, shown = c.p, "parseInt(document.getElementById('bf-steering').textContent)"
    c.wait("Math.abs(%s - 300) <= 3" % shown, 'the beam at 300 degrees, a compass bearing (60 counter-clockwise)')
    p.ev("setDoaConvention('unit'); 1")
    check('the beam\'s angle follows the DoA angles\' setting', p.wait("Math.abs(%s - 60) <= 3" % shown, 10), p.ev(shown))
    p.ev("setDoaConvention('compass'); { window.sent = []; const s = ws.send.bind(ws); ws.send = m => { sent.push(String(m)); s(m); }; } toggleManualSteering(); setManualSteeringAngle('90'); 1")
    check('90 typed as a compass bearing steers to 270', p.ev("sent.includes('STEERING_ANGLE:270.0')"), p.ev("sent.join(' ')"))
    check('and shows as 90, by hand and in the status', p.wait("Math.abs(%s - 90) <= 1 && document.getElementById('manual-steer-val').textContent === '90°'" % shown, 10),
          p.ev("[%s, document.getElementById('manual-steer-val').textContent].join(' ')" % shown))
    c.reload()
    check('and after a reload', p.wait("document.getElementById('manual-steer-val').textContent === '90°'", 10), p.ev("document.getElementById('manual-steer-val').textContent"))
    e = c.new_errors()
    check('beam: no error', not e, e)
    c.stop()
    nothing_refused('beam', r)


def decoder(port):
    """Debug Playback, by clicks: a decoder's test signal made, played, decoded, and each talker at its bearing"""
    r = start('decoder', port)
    if not os.path.exists(os.path.join(KD, 'plugins', 'aprs', 'build')):
        raise AssertionError('the aprs plugin is not built')
    c = Chrome(r.run, 'decoder')
    c.open(r)
    p, one = c.p, '.pb-it[data-id="aprs-three-stations"]'
    # (the sidebar still fills after the start: a click can meet a header that has just moved on)
    shut = "document.querySelector('#pb-section').classList.contains('collapsed')"
    for _ in range(3):
        if p.ev(shut):
            p.click('#pb-section .sb-header .sb-title')
            p.wait('!' + shut, 5)
    c.wait(SHOWN + "(%s)" % json.dumps(one), 'the list of test signals')
    p.click(one + ' .pb-row button')
    c.wait(SHOWN + "(%s) || !!(pbState.gen && pbState.gen.error)" % json.dumps(one + ' .pb-play'), 'the test signal to be made', 180)
    p.click(one + ' .pb-play')
    c.wait("pbState.active && pbState.id === 'aprs-three-stations'", 'the playback')
    ok = p.wait("(r => r && r.length >= 3 && r.every(x => x.ok))(pbCheckRows())", 120)
    check('a decoder\'s test signal: every talker decoded, at its bearing', ok, p.ev("document.getElementById('pb-check').innerText"))
    p.click('#pb-state .pb-stop')
    c.wait("!pbState.active", 'the playback to stop')
    c.frames()
    e = c.new_errors()
    check('debug playback: no error', not e, e)
    c.stop()
    nothing_refused('decoder', r)


PLOT = r"""(async () => {
  document.body.innerHTML = '<div id="h"></div>'; document.body.style.margin = 0;
  const H = document.getElementById('h'), R = {}, near = (a, b, d) => Math.abs(a - b) <= (d || 1e-6);
  const px = (u, x, y) => u.ctx.getImageData(Math.round(x), Math.round(y), 1, 1).data;
  const inked = (u, x, y0, y1) => { for (let y = y0; y < y1; y++) { const p = px(u, x, y); if (p[0] > 150 && p[3] > 150) return true; } return false; };
  const mk = (d, o) => new KPlot(Object.assign({width: 800, height: 280, scales: {y: {range: () => [0, 80]}}, cursor: {show: false},
    series: [{}, {stroke: '#ff0000', width: 2, points: {show: false}}]}, o), d, H);
  const X = (n, a, b) => Array.from({length: n}, (_, i) => a + (b - a) * i / (n - 1));
  let u = mk([X(700, 445, 447), new Array(700).fill(10)]);
  const r = u.over.getBoundingClientRect(), b = u.bbox, d = devicePixelRatio;
  R['the overlay lies on the plot area'] = near(r.left * d, b.left, .1) && near(r.width * d, b.width, .1) && near(r.top * d, b.top, .1) && near(r.height * d, b.height, .1);
  R['the plot area is where the waterfall expects it'] = near(b.left, 50 * d, .6) && near(b.width, 725 * d, .6);
  R['position and value are each other\'s inverse'] = [445, 445.7, 447].every(v => near(u.posToVal(u.valToPos(v, 'x'), 'x'), v)) && near(u.valToPos(0, 'y'), r.height, .02) && near(u.valToPos(80, 'y'), 0);
  let seen = 0;
  u.batch(() => u.setData([X(700, 446, 448), new Array(700).fill(40)]));
  R['batch: scale and picture are new at once'] = near(u.valToPos(446, 'x'), 0) && inked(u, 400 * d, u.valToPos(40, 'y', true) - 2, u.valToPos(40, 'y', true) + 3);
  u.hooks.draw = [() => seen++];
  u.setData(u.data); u.setScale('x', {min: 446.5, max: 447}); u.redraw();
  const before = seen; await 0; await 0;
  R['several changes: one picture'] = before === 0 && seen === 1;
  const ys = new Array(40000).fill(10); ys[23456] = 70; ys[23458] = null;
  u.setData([X(40000, 0, 1), ys]); await 0; await 0;
  const at = u.valToPos(23456 / 39999, 'x', true);
  R['one point in 40000 is still drawn'] = [-1, 0, 1].some(k => inked(u, at + k, u.valToPos(69, 'y', true), u.valToPos(65, 'y', true)));
  u.setData([[0, 1, 2, 3, 4], [40, 40, null, 40, 40]]); await 0; await 0;
  const mid = v => inked(u, u.valToPos(v, 'x', true), u.valToPos(43, 'y', true), u.valToPos(37, 'y', true));
  R['a gap stays a gap'] = mid(.5) && !mid(1.5) && !mid(2.5) && mid(3.5);
  const T = (lo, hi, time) => { u.opts.scales.x = {time}; u.setScale('x', {min: lo, max: hi}); return u._ticks(0, u.ctx); };
  const a = T(445.04, 446.96).text, z = T(1090.00001, 1090.00013), q = T(1798800007, 1798886407, true).at;
  R['labels with equal decimals'] = a.includes('446.0') && a.every(t => /^\d+\.\d$/.test(t));
  R['long labels do not touch'] = z.at.length > 1 && (z.at[1] - z.at[0]) / 0.00012 * r.width >= z.w / d + 7;
  R['time ticks on round local hours'] = q.length > 4 && q.every(t => { const D = new Date(t * 1000); return D.getMinutes() === 0 && D.getSeconds() === 0; });
  u.setSize({width: 500, height: 200}); await 0; await 0;
  R['a new size'] = u.canvas.width === 500 * d && u.over.clientWidth === 425;
  u.destroy();
  R['destroyed: nothing left'] = !H.children.length;
  window.zoomed = [];
  window.zp = mk([X(101, -50, 50), new Array(101).fill(20)], {cursor: {drag: {x: true}}, hooks: {zoom: [(u, lo, hi) => zoomed.push([lo, hi])]}});
  zp.setScale('x', {min: -50, max: 50});
  return JSON.stringify(R);
})()"""


def plots(port):
    """KPlot (scripts/kplot.js) alone in a page: no receiver"""
    run = os.path.join(OUT, 'plots')
    os.makedirs(run, exist_ok=True)
    with open(os.path.join(rig.ROOT, 'scripts', 'kplot.js'), encoding='utf-8') as f:
        code = f.read()
    for scale in (1, 1.5):
        c = Chrome(run, 'plots-%g' % scale, w=900, h=500, scale=scale)
        p = c.p
        p.ev(code + '\n1')
        for what, ok in json.loads(p.ev(PLOT)).items():
            check('plots x%g: %s' % (scale, what), ok)
        p.drag(50 + 725 * 0.25, 100, 50 + 725 * 0.75, 120)
        got = json.loads(p.ev('JSON.stringify([zoomed, zp.scales.x.min, zp.scales.x.max])'))
        check('plots x%g: a drag zooms to what it covers, and only the drag is told' % scale,
              len(got[0]) == 1 and abs(got[1] + 25) < 0.2 and abs(got[2] - 25) < 0.2, got)
        check('plots x%g: no error' % scale, not p.errors(), p.errors())
        c.stop()


OUT, PORT, check = rig.suite()
# (8 ports a group, 'modes' 16: the suite has 100 of its own, the last one taken by tests/run.py)
GROUPS = {'loads': (loads, 0), 'phone': (phone, 8), 'modes': (modes, 16), 'journeys': (journeys, 32), 'decoder': (decoder, 40),
          'early': (early, 48), 'saving': (saving, 56), 'colours': (colours, 64), 'beam': (beam, 72), 'udp': (udp, 80), 'sensors': (sensors, 88), 'plots': (plots, 0)}   # (plots: no receiver, no port)
want = sys.argv[1:] or ['commands'] + list(GROUPS)
if 'commands' in want:
    check.group('commands', commands)
try:
    cdp.find_chrome()
except RuntimeError as e:
    print('SKIP the page in a browser: %s' % e)
else:
    check.side_by_side([(n, GROUPS[n][0], PORT + GROUPS[n][1]) for n in want if n in GROUPS])
check.exit()
