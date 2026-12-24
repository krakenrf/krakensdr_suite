"""A kraken_doa of the test's own (no heimdall: a playback needs none), driven over its
WebSocket as the page does. Python standard library only."""
import base64
import json
import math
import os
import re
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import threading
import time

DECODER_SET = r'Decoder (set to|on)'
LAT, LON = 10.0, 20.0        # the pretended station (map decoders' scenes are built around it)


class WS:
    """The client side of a WebSocket (RFC 6455), as much as this needs."""

    def __init__(self, port, on_text, on_binary):
        raw = socket.create_connection(('127.0.0.1', port), timeout=20)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE       # (its own self-signed certificate)
        self.s = ctx.wrap_socket(raw, server_hostname='localhost')
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(('GET / HTTP/1.1\r\nHost: localhost:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                        'Origin: https://localhost:%d\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n'
                        % (port, port, key)).encode())
        self.buf = b''
        while b'\r\n\r\n' not in self.buf:
            self.buf += self._recv()
        head, self.buf = self.buf.split(b'\r\n\r\n', 1)
        if b' 101 ' not in head.split(b'\r\n')[0]:
            raise ConnectionError('no WebSocket: %r' % head[:200])
        self.on_text, self.on_binary = on_text, on_binary
        self.lock = threading.Lock()
        self.alive = True
        self.s.settimeout(None)
        threading.Thread(target=self._read, daemon=True).start()

    def _recv(self):
        b = self.s.recv(1 << 16)
        if not b:
            raise ConnectionError('closed')
        return b

    def _need(self, n):
        while len(self.buf) < n:
            self.buf += self._recv()
        b, self.buf = self.buf[:n], self.buf[n:]
        return b

    def _frame(self, op, data):
        mask = os.urandom(4)
        n = len(data)
        h = bytes([0x80 | op]) + (bytes([0x80 | n]) if n < 126 else bytes([0xFE]) + struct.pack('>H', n) if n < 65536
                                  else bytes([0xFF]) + struct.pack('>Q', n))
        body = bytes(c ^ mask[i & 3] for i, c in enumerate(data))
        with self.lock:
            self.s.sendall(h + mask + body)

    def send(self, text):
        self._frame(1, text.encode())

    def _read(self):
        parts, kind = [], 0
        try:
            while True:
                a, b = self._need(2)
                n = b & 127
                if n == 126:
                    n = struct.unpack('>H', self._need(2))[0]
                elif n == 127:
                    n = struct.unpack('>Q', self._need(8))[0]
                data = self._need(n)
                op = a & 15
                if op == 8:
                    break
                if op == 9:
                    self._frame(10, data)
                    continue
                if op == 10:
                    continue
                if op:
                    parts, kind = [], op
                parts.append(data)
                if a & 0x80:
                    msg = b''.join(parts)
                    (self.on_text if kind == 1 else self.on_binary)(msg)
        except (OSError, ConnectionError, ValueError):
            pass
        self.alive = False

    def close(self):
        self.alive = False
        try:
            self.s.shutdown(socket.SHUT_RDWR)
            self.s.close()
        except OSError:
            pass


def ang_diff(a, b):
    return (a - b + 540) % 360 - 180


def plot_peak(spec, res):
    """peakAngle of the page's DoA plot (updateData in kraken_doa.html), None = a frame it skips."""
    n = len(spec)
    if not n or sum(1 for v in spec if v > 1e-10) < n * 0.1 or sum(spec) < 1e-6:
        return None
    k = max(range(n), key=spec.__getitem__)
    delta = 0.0
    pl, pr = spec[k - 1], spec[(k + 1) % n]
    if n >= 3 and spec[k] > 0 and pl > 0 and pr > 0:
        y1, y2, y3 = math.log(pl), math.log(spec[k]), math.log(pr)
        den = y1 - 2 * y2 + y3
        if den < -1e-12:
            delta = max(-0.5, min(0.5, 0.5 * (y1 - y3) / den))
    return ((k + delta) * res + 360) % 360


LIVE = {}   # the last process started under each name


class Receiver:
    def __init__(self, root, out, name, ports):
        self.app = os.path.join(root, 'kraken_doa_v2')
        self.dir = os.path.join(out, name)
        self.name = 'kt_' + name
        self.ports = ports          # 8 of its own
        self.p = self.ws = None
        self.mu = threading.RLock()
        self.reset()

    def reset(self):
        with self.mu:
            self.pb, self.talkers, self.events, self.vfo_doa, self.lost = {}, [], {}, {}, {}
            self.notices, self.status = [], {}

    # --- the messages, taken as the page takes them ---
    def _text(self, b):
        try:
            m = json.loads(b.decode('utf-8', 'replace'))
        except ValueError:
            return
        if not isinstance(m, dict):
            return
        with self.mu:
            if isinstance(m.get('digital'), list):
                for st in m['digital']:
                    self._digital(st)
            elif 'rdf' in m:
                self.talkers = m['rdf'].get('talkers') or []
            elif 'rdf_part' in m:
                new = m['rdf_part'].get('talkers') or []
                got = {(t.get('vfo'), t.get('tid')) for t in new}
                self.talkers = new + [t for t in self.talkers if (t.get('vfo'), t.get('tid')) not in got]
            elif 'playback' in m:
                if 'notice' in m['playback']:
                    self.notices.append(m['playback']['notice'])
                else:
                    new = m['playback']
                    if new.get('active') and new.get('id') != self.pb.get('id'):
                        self.talkers, self.events, self.vfo_doa, self.lost = [], {}, {}, {}   # what the last one left
                    self.pb = new

    def _digital(self, st):
        ev = self.events.get(st['id'], [])
        if st.get('history') or (ev and st.get('seq', 0) < ev[-1]['s']):
            ev = []
        for e in st.get('events') or []:
            if not ev or e['s'] > ev[-1]['s']:
                ev.append(e)
            if not e.get('src') and re.match(DECODER_SET, e.get('m') or ''):
                self.vfo_doa.pop(st['id'], None)
        self.events[st['id']] = ev[-5000:]
        self.status[st['id']] = st
        # samples the decoder was too slow for (a machine with too little left for it)
        self.lost[st['id']] = max([st.get('dropped') or 0] + [p.get('dropped') or 0 for p in st.get('plugins') or []])

    def _binary(self, b):
        if len(b) < 8 or struct.unpack_from('<I', b)[0] != 3:
            return
        n, o = struct.unpack_from('<I', b, 4)[0], 8
        try:
            for _ in range(n):
                vid, _off, _bw, na, _r, _blocks, res = struct.unpack_from('<IfIIfIf', b, o)
                o += 28
                spec = struct.unpack_from('<%df' % na, b, o)
                o += 4 * na
                is_3d = struct.unpack_from('<I', b, o)[0]
                o += 4
                if is_3d:
                    o += 12 + 4 * struct.unpack_from('<I', b, o)[0]
                peak = plot_peak(spec, res)
                if peak is not None:
                    with self.mu:
                        self.vfo_doa[vid] = peak
        except struct.error:
            pass

    # --- the process ---
    def start(self, sec=60):
        shutil.rmtree(self.dir, ignore_errors=True)
        cwd, home = os.path.join(self.dir, 'cwd'), os.path.join(self.dir, 'home')
        os.makedirs(os.path.join(cwd, 'testsignal_cache'))
        os.makedirs(home)
        for f in ('kraken_doa.html', 'array_calculator.html', 'opus-decoder.min.js', 'VERSION', 'web_vendor'):
            if os.path.exists(os.path.join(self.app, f)):
                os.symlink(os.path.join(self.app, f), os.path.join(cwd, f))
        web, http, mcp, data, control, mapper, gpsd = self.ports[:7]
        self.settings = os.path.join(cwd, 'doa_settings.json')
        with open(self.settings, 'w') as f:
            json.dump({'web_mapper_ws_port': mapper}, f)
        exe = os.path.join(self.dir, self.name)
        os.symlink(os.path.join(self.app, 'kraken_doa'), exe)
        env = {k: v for k, v in os.environ.items() if not k.startswith('KRAKEN_')}
        # HOME: the plugins' sandbox hides ~/.claude, where this checkout may be
        env.update(HOME=home, KRAKEN_PLUGIN_DIR=os.path.join(self.app, 'plugins'), KRAKEN_WEB_PORT=str(web),
                   KRAKEN_DOA_HTTP_PORT=str(http), KRAKEN_AI_MCP_PORT=str(mcp), KRAKEN_HEIMDALL_DATA_PORT=str(data),
                   KRAKEN_HEIMDALL_CONTROL_PORT=str(control), KRAKEN_GPSD_HOST='127.0.0.1', KRAKEN_GPSD_PORT=str(gpsd),
                   KRAKEN_DOA_VERBOSE_LOG='1', KRAKEN_DOA_NO_TUI='1',
                   # a busy machine plays slower instead of cutting the decoders' input; gnss does all its work
                   # however long it takes (its governor sheds searches by the clock)
                   KRAKEN_DOA_PLAYBACK_WAIT='1', GNSS_GOVERNOR='0')
        if os.environ.get('KT_PYTHON'):
            env['PATH'] = os.path.dirname(os.environ['KT_PYTHON']) + ':' + env.get('PATH', '')   # (one with numpy)
        self.log = os.path.join(self.dir, 'log.txt')
        with open(self.log, 'wb') as f:
            # (in the suite's own process group: the runner's time limit ends it too)
            LIVE[self.name] = self.p = subprocess.Popen([exe], cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT)
        end = time.time() + sec
        while True:
            if self.p.poll() is not None:
                raise RuntimeError('%s ended at once: %s' % (self.name, self.tail()))
            try:
                self.ws = WS(web, self._text, self._binary)
                break
            except OSError as e:
                if time.time() > end:
                    self.stop()
                    raise RuntimeError('%s does not answer after %d s: %s' % (self.name, sec, e))
                time.sleep(0.1)
        self.send('SUBSCRIBE:DOA')
        self.send('LOCATION_SOURCE:static')
        self.send('STATIC_LOCATION:%s,%s,0' % (LAT, LON))
        self.send('PLAYBACK_LIST')
        if not self.wait(lambda: self.pb.get('catalog'), 20):
            raise RuntimeError('%s sends no playback catalogue' % self.name)
        return self

    def send(self, cmd):
        self.ws.send(cmd)

    def wait(self, cond, sec):
        end = time.time() + sec
        while time.time() < end:
            with self.mu:
                v = cond()
            if v:
                return v
            if not self.alive():
                return None
            time.sleep(0.05)
        return None

    def alive(self):
        return self.p is not None and self.p.poll() is None and self.ws is not None and self.ws.alive

    def tail(self, n=600):
        with open(self.log, errors='replace') as f:
            return re.sub(r'\s*\n\s*', ' | ', f.read()[-n:])

    def stop(self):
        if self.ws:
            self.ws.close()
        if self.p and self.p.poll() is None:
            self.p.send_signal(signal.SIGTERM)
            try:
                self.p.wait(15)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
                return 'still running 15 s after SIGTERM'
        return ''
