#!/usr/bin/python3
"""A fake heimdall streaming a coherent array scene, for TEST receivers (README.md).

    /usr/bin/python3 -I fake_heimdall.py --scene scene.json --log cmds.jsonl \
        --data-port P --control-port P2 [--pidfile f]       (needs numpy)

Data port: MCHQ packets of 16384 samples per channel at 2.4 MS/s in
real time, a 1 s loop of the scene: receiver noise per antenna plus signals at
given frequency offsets and MUSIC azimuths (counter-clockwise from ANT0, the
client's convention; a UCA wired clockwise, ANT m at -360 m / M deg).
Control port: heimdall's JSON lines - status at 2 Hz, set_frequency
followed (the header carries the new frequency).

Scene JSON (re-read when it changes):
  channels 5, topology "uca" | "ula" | "custom", radius_m, spacing_m,
  positions [[x, y], ...] or [[x, y, z], ...] (m), center_hz (until the client tunes),
  noise 6.0 (std per I/Q, counts), noise_source false (identical noise on
  every antenna + the header flag), cal_stale false, conj false (an
  uncorrected spectral inversion: every sample conjugated),
  signals: [{f: offset Hz (integer), az: deg, el: deg (0), amp: counts, type: cw | fm |
            band, dev: Hz, fm: Hz, bw: Hz, burst: [t0, dur] s within the loop}]
Logs every control command to --log (one JSON object a line); prints
"fake heimdall up" once both ports listen.
"""
import argparse, json, os, signal, socket, struct, threading, time
import numpy as np

ap = argparse.ArgumentParser()
ap.add_argument('--scene', required=True)
ap.add_argument('--log', required=True)
ap.add_argument('--data-port', type=int, required=True)
ap.add_argument('--control-port', type=int, required=True)
ap.add_argument('--pidfile')
args = ap.parse_args()
LIVE = (8070, 8080, 8081, 8091, 8092, 1234)
if args.data_port in LIVE or args.control_port in LIVE:
    ap.error('the live stack uses ports %s: pick test ports' % (LIVE,))

FS = 2400000
N = 16384
NPK = 146
L = N * NPK  # ~1 s loop of whole packets (prebuilt, so Python keeps real time)
C = 299792458.0

lock = threading.Lock()
running = True
state = {'center': None, 'cfg': {}, 'mtime': None, 'buf': None, 'M': 5, 'noise': False, 'stale': False,
         'gen': 0, 'counter': 0}


def log(text):
    with open(args.log, 'a') as f:
        f.write(json.dumps({'t': time.time(), 'cmd': text}) + '\n')


def positions(cfg, M):
    t = cfg.get('topology', 'uca')
    if t == 'ula':
        d = float(cfg.get('spacing_m', 0.3))
        return np.array([[-m * d, 0.0] for m in range(M)]), 'ula'   # element 0 leftmost (distance to the left)
    if t == 'custom':
        p = np.array(cfg['positions'][:M], dtype=float)
        return np.pad(p, ((0, 0), (0, 3 - p.shape[1]))), 'custom'
    r = float(cfg.get('radius_m', 0.294))
    a = -2 * np.pi * np.arange(M) / M
    return np.stack([r * np.cos(a), r * np.sin(a)], 1), 'uca'


def build(cfg, center):
    M = int(cfg.get('channels', 5))
    rng = np.random.default_rng(int(cfg.get('seed', 7)))
    sig = float(cfg.get('noise', 6.0))
    t = np.arange(L) / FS
    if cfg.get('noise_source'):
        common = (rng.standard_normal(L) + 1j * rng.standard_normal(L)).astype(np.complex64) * np.float32(sig * 3)
        x = np.repeat(common[None, :], M, 0)
    else:
        # noise_ch: each antenna's own noise std (unequal tuners)
        nch_sig = np.array(cfg.get('noise_ch', [sig] * M), np.float32)[:M, None]
        x = ((rng.standard_normal((M, L)) + 1j * rng.standard_normal((M, L))) * nch_sig).astype(np.complex64)
        pos, topo = positions(cfg, M)
        # an imperfect array: per-element gain (dB std), phase (deg std) and
        # position (m std) errors the client's model doesn't know
        erng = np.random.default_rng(int(cfg.get('err_seed', 3)))
        eg = 10 ** (erng.standard_normal(M) * float(cfg.get('gain_err_db', 0)) / 20)
        ep = np.deg2rad(erng.standard_normal(M) * float(cfg.get('phase_err_deg', 0)))
        epos = erng.standard_normal((M, 2)) * float(cfg.get('pos_err_m', 0))
        elem = (eg * np.exp(1j * ep)).astype(np.complex64)
        pos_true = pos.copy()
        pos_true[:, :2] += epos
        z = pos[:, 2] if pos.shape[1] > 2 else np.zeros(M)
        for s in cfg.get('signals', []):
            f = round(float(s['f']) * L / FS) * FS / L   # whole cycles in the loop
            amp = float(s.get('amp', 20))
            typ = s.get('type', 'cw')
            if typ == 'fm':
                fmod = round(float(s.get('fm', 1000)) * L / FS) * FS / L
                ph = 2 * np.pi * f * t + (float(s.get('dev', 2500)) / fmod) * np.sin(2 * np.pi * fmod * t)
                w = np.exp(1j * ph)
            elif typ == 'am':
                fmod = round(float(s.get('fm', 700)) * L / FS) * FS / L
                w = (1 + float(s.get('depth', 0.8)) * np.sin(2 * np.pi * fmod * t)) * np.exp(2j * np.pi * f * t) / np.sqrt(1 + float(s.get('depth', 0.8)) ** 2 / 2)
            elif typ in ('nbfm', 'wbfm'):
                # an FM voice / programme stand-in: a low-passed noise message
                dev = float(s.get('dev', 2500 if typ == 'nbfm' else 60000))
                mb = float(s.get('mbw', 3000 if typ == 'nbfm' else 15000))
                spec = np.fft.fft(rng.standard_normal(L))
                fr_ = np.fft.fftfreq(L, 1 / FS)
                spec[np.abs(fr_) > mb] = 0
                msg = np.real(np.fft.ifft(spec)); msg /= np.max(np.abs(msg)) + 1e-12
                ph = 2 * np.pi * f * t + 2 * np.pi * dev * np.cumsum(msg) / FS
                ph -= np.linspace(0, ph[-1] - ph[0] - 2 * np.pi * f * L / FS, L)   # (loop-continuous)
                w = np.exp(1j * ph)
            elif typ == 'band':
                bw = float(s.get('bw', 50000))
                spec = np.fft.fft(rng.standard_normal(L) + 1j * rng.standard_normal(L))
                fr = np.fft.fftfreq(L, 1 / FS)
                spec[np.abs(fr - f) > bw / 2] = 0
                w = np.fft.ifft(spec)
                w /= np.sqrt(np.mean(np.abs(w) ** 2))
            else:
                w = np.exp(2j * np.pi * f * t)
            w = (w * amp).astype(np.complex64)
            if 'burst' in s:
                t0, dur = s['burst']
                g = np.zeros(L, np.float32)
                g[int(t0 * FS):int((t0 + dur) * FS)] = 1
                w = w * g
            lam = C / (center + f)
            # paths: [[az, relative amplitude, delay in samples], ...] - the
            # direct one first (multipath: more)
            for paz, pamp, pdel in s.get('paths', [[float(s['az']), 1.0, 0]]):
                th = np.deg2rad(float(paz))
                if topo == 'ula':
                    ph = 2 * np.pi * pos_true[:, 0] * np.sin(th) / lam
                else:
                    e = np.deg2rad(float(s.get('el', 0)))
                    ph = 2 * np.pi * ((pos_true[:, 0] * np.cos(th) + pos_true[:, 1] * np.sin(th)) * np.cos(e) + z * np.sin(e)) / lam
                a = (elem * np.exp(1j * ph)).astype(np.complex64)
                ww = np.roll(w, int(pdel)) * np.complex64(pamp * np.exp(1j * 0.7 * pdel)) if pdel or pamp != 1.0 else w
                x += a[:, None] * ww[None, :]
            if True:
                # the model match of this signal's direct path (as array_cal.md's 0.56-0.72)
                th = np.deg2rad(float(s['az']))
                if topo == 'ula':
                    am = np.exp(2j * np.pi * pos[:, 0] * np.sin(th) / lam)
                else:
                    am = np.exp(2j * np.pi * (pos[:, 0] * np.cos(th) + pos[:, 1] * np.sin(th)) / lam)
                at = elem * np.exp(2j * np.pi * ((pos_true[:, 0] * np.cos(th) + pos_true[:, 1] * np.sin(th)) if topo != 'ula' else pos_true[:, 0] * np.sin(th)) / lam)
                match = abs(np.vdot(am, at)) ** 2 / (np.vdot(am, am).real * np.vdot(at, at).real)
                print('signal %+.0f Hz az %s: model match %.2f' % (f, s['az'], match), flush=True)
    if cfg.get('conj'):
        x = np.conj(x)
    u = np.empty((M, L, 2), np.uint8)
    u[:, :, 0] = np.clip(np.round(127.5 + x.real), 0, 255)
    u[:, :, 1] = np.clip(np.round(127.5 + x.imag), 0, 255)
    return M, [u[:, p * N:(p + 1) * N, :].tobytes() for p in range(NPK)]


def reload():
    try:
        m = os.stat(args.scene).st_mtime_ns
    except OSError:
        return
    if m == state['mtime']:
        return
    try:
        with open(args.scene) as f:
            cfg = json.load(f)
    except Exception:
        return
    state['mtime'] = m
    center = state['center'] or float(cfg.get('center_hz', 433.9e6))
    t0 = time.time()
    M, u = build(cfg, center)
    with lock:
        state['cfg'] = cfg
        state['M'] = M
        state['buf'] = u
        state['noise'] = bool(cfg.get('noise_source'))
        state['stale'] = bool(cfg.get('cal_stale'))
        state['built_center'] = center
        state['gen'] += 1
    print('scene built (%d ch, %.1f s, centre %.3f MHz, noise_source %s)' % (M, time.time() - t0, center / 1e6, state['noise']), flush=True)


def status_obj(reply):
    o = {'status': 'success'} if reply else {}
    with lock:
        c = state['center'] or 433.9e6
        M = state['M']
    o['settings'] = {'center_freq': int(c), 'gain': 30.0, 'sample_rate': FS, 'rtl_tcp_channel': 0}
    o['num_channels'] = M
    o['max_elements'] = 8
    o['reconfiguring'] = False
    o['operating_mode'] = 'coherent'
    o['wideband_enabled'] = False
    o['generic_rtlsdr'] = False
    o['calibration_hold'] = False
    o['cooldown_active'] = False
    o['cooldown_remaining_ms'] = 0
    o['coherence_events'] = 0
    o['recovering'] = False
    o['version'] = {'text': 'fake', 'count': 1, 'hash': 'fake000', 'date': '2026-11-18', 'branch': 'fake', 'modified': False, 'shallow': False, 'source': 'build'}
    return o


def handle(text):
    log(text)
    try:
        o = json.loads(text)
    except Exception:
        return {'status': 'error'}
    if 'set_frequency' in o:
        f = float(o['set_frequency'].get('frequency', 0))
        if f > 0:
            with lock:
                changed = state['center'] != f
                state['center'] = f
                state['counter'] += 1
            if changed:
                state['mtime'] = None   # rebuild the scene at the new centre (wavelengths)
        return {'status': 'success'}
    if 'get_status' in text:
        return status_obj(True)
    return {'status': 'success'}


def send_line(s, obj):
    try:
        s.sendall((json.dumps(obj, separators=(',', ':')) + '\n').encode())
        return True
    except OSError:
        return False


ctl_clients = []


def ctl_client(s):
    buf = b''
    s.settimeout(0.3)
    while running:
        try:
            d = s.recv(65536)
        except socket.timeout:
            continue
        except OSError:
            break
        if not d:
            break
        buf += d
        while b'\n' in buf:
            line, buf = buf.split(b'\n', 1)
            line = line.strip()
            if line.startswith(b'{'):
                r = handle(line.decode('utf-8', 'replace'))
                if r is not None:
                    send_line(s, r)
    with lock:
        if s in ctl_clients:
            ctl_clients.remove(s)
    s.close()


def listener(port, backlog):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', port))
    s.listen(backlog)
    return s


CTL_L = listener(args.control_port, 4)
DATA_L = listener(args.data_port, 2)


def ctl_loop():
    L_ = CTL_L
    L_.settimeout(0.2)
    while running:
        try:
            c, _ = L_.accept()
        except (socket.timeout, OSError):
            continue
        with lock:
            ctl_clients.append(c)
        threading.Thread(target=ctl_client, args=(c,), daemon=True).start()
    L_.close()


def status_loop():
    last = (time.time(), 0)
    while running:
        reload()
        if time.time() - last[0] >= 5:
            n = state.get('sent', 0)
            print('rate %.1f packets/s (real time %.1f)' % ((n - last[1]) / (time.time() - last[0]), FS / N), flush=True)
            last = (time.time(), n)
        o = status_obj(False)
        with lock:
            cl = list(ctl_clients)
        for c in cl:
            send_line(c, o)
        time.sleep(0.5)


def data_loop():
    L_ = DATA_L
    L_.setblocking(False)   # (a 50 ms accept timeout per packet held the stream at 20 packets/s)
    clients = []
    pos = 0
    t_next = time.time()
    period = N / FS
    while running:
        try:
            c, _ = L_.accept()
            c.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
            clients.append(c)
        except (socket.timeout, OSError):
            pass
        now = time.time()
        if now < t_next:
            time.sleep(min(t_next - now, 0.004))
            continue
        if now - t_next > 0.5:
            t_next = now
        t_next += period
        with lock:
            u = state['buf']
            M = state['M']
            # flag_lag: the header's noise flag trails the samples by that many packets (as heimdall's can)
            lag = int(state['cfg'].get('flag_lag', 0))
            hist = state.setdefault('flag_hist', [])
            hist.append(state['noise'])
            del hist[:-(lag + 1)]
            noise = hist[0]
            stale = state['stale']
            center = state.get('built_center') or state['center'] or 433.9e6
            counter = state['counter']
        if u is None or not clients:
            continue
        payload = u[pos % len(u)]
        pos += 1
        state['sent'] = state.get('sent', 0) + 1
        phase = 4 | (0x200 if stale else 0)
        h = struct.pack('>8I', 0x4D434851, M, N, phase, 1 if noise else 0, counter, 0, 0)
        meta = b''.join(struct.pack('<ff', center, 30.0) for _ in range(M))
        pkt = h + meta + payload
        for c in list(clients):
            try:
                c.sendall(pkt)
            except OSError:
                clients.remove(c)
                c.close()
    L_.close()


def stop(*_):
    global running
    running = False


signal.signal(signal.SIGTERM, stop)
signal.signal(signal.SIGINT, stop)
reload()
for f in (ctl_loop, status_loop, data_loop):
    threading.Thread(target=f, daemon=True).start()
if args.pidfile:
    with open(args.pidfile, 'w') as f:
        f.write('%d\n' % os.getpid())
print('fake heimdall up', flush=True)
while running:
    time.sleep(0.2)
time.sleep(0.3)
print('fake heimdall stopped', flush=True)
