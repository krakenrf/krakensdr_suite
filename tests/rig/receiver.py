# SPDX-License-Identifier: MIT
"""A real kraken_doa on ports of its own, and a client for it (README.md).

    import rig, receiver
    r = receiver.Receiver(OUT + '/uca', 'kt_uca', port, heimdall=h, settings={...}).start()   # h: a rig.Heimdall
    c = r.client()                       # its WebSocket, as the page uses it
    c.send('FREQ:446'); c.wait(lambda: c.json.get('system_status', {}).get('phase_state') == 4, 30, 'calibrated')
    az = c.bearings(0, 10)               # the next 10 bearings of VFO 0 (MUSIC's azimuth, degrees)
    r.stop()

Without heimdall= it gets the page-test kit's fake heimdall with `scene`
(kraken_doa_v2/tools/pagetest/README.md: Stack does the starting and stopping).
"""
import base64
import json
import os
import re
import select
import signal
import socket
import ssl
import struct
import sys
import threading
import time

import numpy as np

import rig

KD = os.path.join(rig.ROOT, 'kraken_doa_v2')
KIT = os.path.join(KD, 'tools', 'pagetest')
sys.path.insert(0, KIT)
import stack  # noqa: E402

# the kit's port register: one of this process (the runner gave us the ports; a run by hand takes them
# again while the last one's connections time out)
stack.REG = os.path.join(os.environ.get('KT_OUT') or os.path.join(rig.ROOT, 'tests', 'out', 'by-hand'), 'ports-%d' % os.getpid())
stack.port_free = lambda port: True


def alive(pid):
    try:
        with open('/proc/%d/stat' % pid) as f:
            return f.read().rsplit(')', 1)[1].split()[0] not in 'ZX'
    except OSError:
        return False


class Receiver:
    """kraken_doa as the process `name` (kt_..., 15 characters at most) in the folder `run`, on the 8 ports
    from `port` (web, DoA HTTP, AI, data, control, mapper, gpsd, -)."""

    def __init__(self, run, name, port, heimdall=None, scene=None, settings=None, files=None, env=None):
        assert name.startswith('kt_')
        os.makedirs(run, exist_ok=True)
        self.run, self.name = run, name
        # (nothing may ask the internet for the road data's list)
        e = {'KRAKEN_ROADS_CATALOG': 'http://127.0.0.1:%d/none.json' % (port + 7)}
        if heimdall:
            e.update(KRAKEN_HEIMDALL_DATA_PORT=str(heimdall.data_port), KRAKEN_HEIMDALL_CONTROL_PORT=str(heimdall.control))
        e.update(env or {})
        self.scene_file = self.settings_file = None
        if scene is not None:
            self.scene_file = os.path.join(run, 'fh_scene.json')
            rig.write_json(self.scene_file, scene)
        if settings is not None:
            self.settings_file = os.path.join(run, 'first_settings.json')
            rig.write_json(self.settings_file, settings)
        self.st = stack.Stack(run, exe=os.path.join(KD, 'kraken_doa'), scene=self.scene_file, settings=self.settings_file,
                              files=files, name=name, base=port, heimdall=heimdall is None, env=e)

    def start(self):
        rig.running.append(self)
        self.st.start()
        self.ports, self.url = self.st.ports, self.st.url
        return self

    @property
    def log(self):
        return os.path.join(self.run, 'run', 'rx.log')

    def log_text(self):
        with open(self.log, errors='replace') as f:
            return f.read()

    def refused(self):
        """the commands it refused or could not read so far"""
        return re.findall(r"^.*(?:Rejected control message|Ignoring malformed control message): .*$", self.log_text(), re.M)

    def check(self):
        for who, log in (('receiver', 'rx.log'), ('heimdall', 'fh.log')):
            pid = self.st.state.get('pids', {}).get(who)
            if pid and not alive(pid):
                raise rig.Died('the %s ended by itself. The end of its log:\n%s' % (
                    self.name if who == 'receiver' else 'fake heimdall', rig.tail(os.path.join(self.run, 'run', log))))

    def restart(self):
        """the receiver alone, in its folder; heimdall goes on"""
        self.st.restart_receiver()

    def ask_stop(self):
        for pid in self.st.state.get('pids', {}).values():
            if alive(pid) and (self.name in stack.cmdline(pid) or 'fake_heimdall.py' in stack.cmdline(pid)):
                os.kill(pid, signal.SIGTERM)

    def stop(self, sec=None):
        if self in rig.running:
            rig.running.remove(self)
        return self.st.stop()

    def client(self, sec=30):
        return Client(self, sec)

    def scene(self, scene):
        rig.write_json(self.scene_file, scene)

    def doa_csv(self):
        """DOA_value.html, as the Android app reads it: [[field, ...], ...]"""
        with socket.create_connection(('127.0.0.1', self.ports['doa_http']), timeout=10) as s:
            s.sendall(b'GET /DOA_value.html HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n')
            head, body, n = b'', b'', None
            while True:
                d = s.recv(1 << 16)
                if not d:
                    break
                head += d
                if n is None and b'\r\n\r\n' in head:
                    h, body = head.split(b'\r\n\r\n', 1)
                    n = int(re.search(rb'(?i)content-length: *(\d+)', h).group(1))
                elif n is not None:
                    body += d
                if n is not None and len(body) >= n:
                    break
        return [[x.strip() for x in line.split(',')] for line in body.decode().splitlines() if line.strip()]


class Client:
    """The page's WebSocket: every message collected by a thread. json: the last value of each top-level key;
    settings: the last value of every command it told the pages, by prefix"""

    def __init__(self, owner, sec=30):
        self.owner, port = owner, owner.ports['web']
        ctx = ssl.create_default_context()
        ctx.check_hostname, ctx.verify_mode = False, ssl.CERT_NONE
        self.s = ctx.wrap_socket(socket.create_connection(('127.0.0.1', port), timeout=sec), server_hostname='localhost')
        self.s.sendall(('GET / HTTP/1.1\r\nHost: localhost:%d\r\nOrigin: https://localhost:%d\r\nUpgrade: websocket\r\n'
                        'Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n'
                        % (port, port, base64.b64encode(os.urandom(16)).decode())).encode())
        buf = b''
        while b'\r\n\r\n' not in buf:
            d = self.s.recv(4096)
            if not d:
                raise OSError('the receiver closed the connection')
            buf += d
        head, self.buf = buf.split(b'\r\n\r\n', 1)
        if b' 101 ' not in head.split(b'\r\n')[0]:
            raise OSError(head.decode(errors='replace'))
        self.json, self.settings, self.counts, self.doa, self.closed = {}, {}, {}, {}, False
        self.beams = {}                     # VFO -> its beam's last spectrum (parse_beam)
        self.n = 0
        self.cv = threading.Condition()
        self.lock = threading.Lock()        # (one TLS object: not read and written at once)
        self.s.setblocking(False)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        try:
            while not self.closed:
                if not self.s.pending():
                    select.select([self.s], [], [], 0.5)
                try:
                    with self.lock:
                        d = self.s.recv(1 << 18)
                except (ssl.SSLWantReadError, ssl.SSLWantWriteError):
                    continue
                if not d:
                    break
                self.buf += d
                self._frames()
        except (OSError, ValueError):
            pass
        with self.cv:
            self.closed = True
            self.cv.notify_all()

    def _frames(self):
        # (the receiver doesn't fragment: a message is one frame)
        while len(self.buf) >= 2:
            n, off = self.buf[1] & 0x7F, 2
            if n == 126:
                n, off = struct.unpack('>H', self.buf[2:4])[0] if len(self.buf) >= 4 else 1 << 62, 4
            elif n == 127:
                n, off = struct.unpack('>Q', self.buf[2:10])[0] if len(self.buf) >= 10 else 1 << 62, 10
            if len(self.buf) < off + n:
                return
            op, p = self.buf[0] & 15, self.buf[off:off + n]
            self.buf = self.buf[off + n:]
            if op == 9:
                self._frame(0x8A, p)
            else:
                self._message(op, p)

    def _message(self, op, p):
        with self.cv:
            self.n += 1
            if op == 1:
                t = p.decode(errors='replace')
                if t.startswith('{'):
                    try:
                        j = json.loads(t)
                    except ValueError:
                        j = {'bad_json': t[:300]}
                    self.json.update(j)
                    if 'sync_cmd' in j:
                        k, _, v = j['sync_cmd'].partition(':')
                        self.settings[k] = v
            elif op == 2 and len(p) >= 8:
                kind = struct.unpack_from('<I', p)[0]
                self.counts[kind] = self.counts.get(kind, 0) + 1
                if kind == 3:
                    self.doa = parse_doa(p)
                    self.doa_n = self.counts[3]
                elif kind == 4:
                    b = parse_beam(p)
                    self.beams[b['vfo']] = dict(b, n=self.beams.get(b['vfo'], {}).get('n', 0) + 1)
            self.cv.notify_all()

    def _frame(self, op, data):
        n, mask = len(data), os.urandom(4)
        h = bytes([op, 0x80 | n]) if n < 126 else bytes([op, 0x80 | 126]) + struct.pack('>H', n)
        out = h + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        end = time.time() + 20
        while out:
            try:
                with self.lock:
                    out = out[self.s.send(out):]
            except (ssl.SSLWantReadError, ssl.SSLWantWriteError):
                if time.time() > end:
                    raise OSError('the receiver takes no commands')
                select.select([], [self.s], [], 0.1)

    def send(self, *commands):
        for c in commands:
            self._frame(0x81, c.encode())

    def wait(self, cond, sec, what):
        """until cond() is true: tested after every message"""
        end = time.time() + sec
        with self.cv:
            while True:
                v = cond()
                if v:
                    return v
                self.owner.check()
                if self.closed:
                    raise AssertionError('the receiver closed the connection, waiting for %s' % what)
                if time.time() > end:
                    raise AssertionError('waited %d s for %s; the last status: %s' % (
                        sec, what, str({k: v for k, v in self.json.get('system_status', {}).items() if k in (
                            'phase_state', 'noise_source', 'active_elements', 'independent', 'wideband', 'sweep')})))
                self.cv.wait(0.5)

    def status(self):
        return self.json.get('system_status', {})

    def bearings(self, vfo, n=10, sec=60):
        """the azimuth of the largest peak in each of the next n DoA frames, and the last frame's curve"""
        out, seen = [], self.counts.get(3, 0)
        for _ in range(n):
            self.wait(lambda: self.counts.get(3, 0) > seen and vfo in self.doa and self.doa[vfo].max() > 0, sec,
                      'a DoA frame of VFO %d' % vfo)
            with self.cv:
                seen, curve = self.counts[3], self.doa[vfo]
            out.append(peaks(curve)[0])
        return out, curve

    def close(self):
        self.closed = True
        try:
            self.s.close()
        except OSError:
            pass


def parse_beam(p):
    """a type 4 message: a beam's spectrum over its VFO, dB over its own noise floor (build_beamformed_fft_message)"""
    vfo, mhz, bw, n, deg, boost = struct.unpack_from('<IffIff', p, 4)
    return {'vfo': vfo, 'mhz': mhz, 'bw_mhz': bw, 'deg': deg, 'boost_db': boost,
            'db': np.frombuffer(p, 'u1', n, len(p) - n).astype(float) * 120 / 255}


def parse_doa(p):
    """a type 3 message -> {VFO id: MUSIC's curve over 0..360 degrees} (src/message_builders.cpp)"""
    count, o, out = struct.unpack_from('<I', p, 4)[0], 8, {}
    for _ in range(count):
        vfo, n = struct.unpack_from('<I', p, o)[0], struct.unpack_from('<I', p, o + 12)[0]
        o += 28
        out[vfo] = np.frombuffer(p, '<f4', n, o).astype(float)
        o += 4 * n + 4
        if struct.unpack_from('<I', p, o - 4)[0]:       # 3D: the elevation's curve
            o += 12 + 4 * struct.unpack_from('<I', p, o)[0]
    return out


def peaks(curve):
    """the azimuths of the curve's peaks, the highest first (parabola through the three bins)"""
    n = len(curve)
    left, right = np.roll(curve, 1), np.roll(curve, -1)
    at = [i for i in np.nonzero((curve > left) & (curve >= right))[0]]
    at.sort(key=lambda i: -curve[i])
    out = []
    for i in at:
        a, b, c = left[i], curve[i], right[i]
        d = 0.5 * (a - c) / (a - 2 * b + c) if a - 2 * b + c else 0
        out.append(((i + d) * 360.0 / n) % 360)
    return out or [0.0]
