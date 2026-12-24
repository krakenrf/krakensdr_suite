# SPDX-License-Identifier: MIT
"""The real heimdall on fake dongles (README.md), for the suites.

    import rig
    exe = rig.build(OUT)                                 # links the checkout's heimdall to the fake
    h = rig.Heimdall(exe, OUT + '/a', port=36000).start()
    h.wait_calibrated()
    with h.data() as d:
        p = d.packet()                                   # one 8091 packet, header decoded
        print(rig.against_ref(p.iq))                     # [(coherence, degrees), ...] of every channel
    h.stop()

Needs numpy, g++ and make. Every process is stopped by its pid; one that dies
on its own raises Died with the end of its log.
"""
import atexit
import json
import os
import platform
import shutil
import signal
import socket
import struct
import subprocess
import threading
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
FS = 2400000
MAGIC = 0x4D434851
# a band wider than the tuner range: every tuner sees 2.4 MHz of the same
# noise-like signal at -18 dBFS wherever it stands (what the array's phases are read from)
EVERYWHERE = {'type': 'band', 'hz': 895e6, 'bw_hz': 1800e6, 'dbfs': 10.75}
SCENE = {'noise_dbfs': -45, 'signals': [EVERYWHERE]}

running = []        # what stop_all() stops at the end (Process, receiver.Receiver)


class Died(Exception):
    pass


def tail(path, n=25):
    try:
        with open(path, errors='replace') as f:
            return ''.join(f.readlines()[-n:])
    except OSError as e:
        return str(e)


def unsupported():
    """Why the rig can't run here, or ''."""
    if platform.system() != 'Linux':
        return 'the fake dongles are for Linux'
    for t in ('g++', 'make'):
        if not shutil.which(t):
            return 'needs %s' % t
    if not os.path.exists(os.path.join(ROOT, 'librtlsdr', 'include', 'rtl-sdr.h')):
        return 'needs the librtlsdr checkout (make -C heimdall_v2)'
    return ''


def build(out, jobs=None):
    """heimdall, linked to the fake librtlsdr: the checkout's own objects (compiled first if they are
    missing or old), no libusb. Returns the executable, <out>/rig/kt_heimdall."""
    d = os.path.join(out, 'rig')
    os.makedirs(d, exist_ok=True)
    exe, lib, log = (os.path.join(d, x) for x in ('kt_heimdall', 'librtlsdr.a', 'build.txt'))
    obj = os.path.join(d, 'fakertl.o')
    with open(log, 'wb') as f:
        for cmd in (['g++', '-O2', '-std=c++17', '-Wall', '-Wextra', '-Wno-unused-parameter',
                     '-I' + os.path.join(ROOT, 'librtlsdr', 'include'), '-c', os.path.join(HERE, 'fakertl.cpp'), '-o', obj],
                    ['ar', 'rcs', lib, obj],
                    # (no RTLSDR_UPDATE_SH: make must not look for a newer librtlsdr on the network)
                    ['make', '-C', os.path.join(ROOT, 'heimdall_v2'), '-j%s' % (jobs or os.environ.get('KT_JOBS', '2')),
                     'TARGET=' + exe, 'RTLSDR_LIB=' + lib, 'LIBUSB_LIBS=', 'RTLSDR_UPDATE_SH=']):
            if subprocess.call(cmd, stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL):
                f.flush()
                raise Died('the rig does not build (%s):\n%s' % (log, tail(log)))
    syms = subprocess.run(['nm', '-C', exe], capture_output=True, text=True).stdout
    if 'libusb_' in syms or 'note_gpio' not in syms:
        raise Died('%s is not linked to the fake librtlsdr' % exe)
    return exe


def write_json(path, obj):
    """atomically: the fake reads the file again when it changes"""
    with open(path + '.new', 'w') as f:
        json.dump(obj, f)
    os.replace(path + '.new', path)


class Process:
    """One process of ours: its own session and log, stopped by its pid."""

    def __init__(self, cmd, cwd, env, log):
        self.log, self.name = log, os.path.basename(cmd[0])
        # (setpriv: ends with the thread that started it, whatever happens to this script)
        die = ['setpriv', '--pdeathsig', 'TERM'] if shutil.which('setpriv') else []
        with open(log, 'ab') as f:
            self.p = subprocess.Popen(die + cmd, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=f, stderr=f,
                                      start_new_session=True)
        running.append(self)

    def check(self):
        if self.p.poll() is not None:
            raise Died('%s ended by itself (%s). The end of its log:\n%s' % (self.name, self.p.returncode, tail(self.log)))

    def ask_stop(self):
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGTERM)

    def stop(self, sec=20):
        """SIGTERM, SIGKILL after sec; its exit code, None = it had to be killed"""
        if self in running:
            running.remove(self)
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGTERM)
            try:
                return self.p.wait(sec)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
                return None
        return self.p.returncode


@atexit.register
def stop_all():
    for x in list(running):
        x.ask_stop()
    for x in list(running):
        x.stop(5)


def on_term(*_):
    # the runner's time limit. (Not an exception: the interpreter would wait for the groups' threads first)
    stop_all()
    os._exit(143)


signal.signal(signal.SIGTERM, on_term)


class Heimdall:
    """The rig's heimdall in the folder `run`, on ports port (web), +1 data, +2 control, +3 rtl_tcp."""

    def __init__(self, exe, run, port, args=('-n', '5'), scene=SCENE, **fake):
        self.exe, self.run, self.args = exe, run, list(args)
        self.web, self.data_port, self.control, self.rtl_tcp = port, port + 1, port + 2, port + 3
        os.makedirs(run, exist_ok=True)
        self.log = os.path.join(run, 'heimdall.log')
        self.gpio_log = os.path.join(run, 'gpio.txt')
        self.conf = os.path.join(run, 'heimdall_settings.conf')
        self._scene, self._ctl, self._once = os.path.join(run, 'scene.json'), os.path.join(run, 'ctl.json'), 0
        self.ctl_now = {}
        write_json(self._scene, scene)
        self.env = dict(os.environ, HEIMDALL_VERBOSE_LOG='1', FAKE_SCENE=self._scene, FAKE_CTL=self._ctl,
                        FAKE_GPIO_LOG=self.gpio_log, FAKE_DEVICES='5',
                        FAKE_PORTS='8070=%d,8091=%d,8092=%d,1234=%d' % (self.web, self.data_port, self.control, self.rtl_tcp))
        self.env.pop('KRAKEN_RESTART_EXIT', None)
        self.env.update({'FAKE_' + k.upper(): str(v) for k, v in fake.items()})
        self.proc = self._sock = None
        self._rx, self._lock = b'', threading.RLock()

    def start(self, sec=60):
        shutil.copy(os.path.join(ROOT, 'heimdall_v2', 'index.html'), self.run)
        self.proc = Process([self.exe] + self.args, self.run, self.env, self.log)
        self.wait(lambda s: True, sec, 'an answer on the control port')
        return self

    def stop(self):
        self.hang_up()
        return self.proc.stop() if self.proc else None

    # --- the fake's knobs ---
    def scene(self, scene):
        self._again(lambda: write_json(self._scene, scene), 'fakertl: scene read again')

    def ctl(self, **kv):
        """phase_deg=[..], stall=[dev..]; the other one stays"""
        self.ctl_now.update(kv)
        self._again(lambda: write_json(self._ctl, self.ctl_now), 'fakertl: control file read')

    def once(self, dev, **what):
        """lose=packets, fail_tunes=n, fail_gains=n: the next ones of that dongle"""
        self._once += 1
        self.ctl(once=dict({'id': self._once, 'dev': dev}, **what))

    def _again(self, write, line):
        n = self.log_text().count(line)
        write()
        self.until(lambda: self.log_text().count(line) > n, 20, 'the fake to read its file')

    def log_text(self):
        with open(self.log, errors='replace') as f:
            return f.read()

    def gpio(self):
        """every GPIO write so far: (device, pin, value)"""
        if not os.path.exists(self.gpio_log):
            return []
        with open(self.gpio_log) as f:
            return [tuple(int(x) for x in line.split()) for line in f if line.endswith('\n')]

    # --- 8092 ---
    def raw(self, data, sec=30, replies=1):
        """the bytes sent on the rig's one control connection; the reply (a line with "status": the 2 Hz
        broadcasts have none), or a list of them when replies > 1"""
        self.proc.check()
        end, got = time.time() + sec, []
        with self._lock:
            try:
                if self._sock is None:
                    self._sock, self._rx = socket.create_connection(('127.0.0.1', self.control), timeout=sec), b''
                self._sock.sendall(data)
                while len(got) < replies:
                    if b'\n' in self._rx:
                        line, self._rx = self._rx.split(b'\n', 1)
                        o = json.loads(line) if line.strip() else {}
                        if 'status' in o:
                            got.append(o)
                        continue
                    self._sock.settimeout(max(0.1, end - time.time()))
                    d = self._sock.recv(65536)
                    if not d:
                        raise OSError('8092 hung up')
                    self._rx += d
            except OSError:
                self.hang_up()
                raise
        return got[0] if replies == 1 else got

    def hang_up(self):
        if self._sock:
            self._sock.close()
        self._sock = None

    def ask(self, command, **kv):
        return self.raw(json.dumps(dict({'command': command}, **kv)).encode() + b'\n')

    def do(self, command, **kv):
        r = self.ask(command, **kv)
        if r.get('status') != 'success':
            raise AssertionError('%s %s: %s' % (command, kv, r))
        return r

    def status(self):
        return self.ask('get_status')

    # --- waiting ---
    def until(self, fn, sec, what):
        """fn()'s first true value; a dead heimdall or no such value in sec raises"""
        end = time.time() + sec
        while True:
            self.proc.check()
            v = fn()
            if v:
                return v
            if time.time() > end:
                raise AssertionError('waited %d s for %s' % (sec, what))
            time.sleep(0.05)

    def wait(self, cond, sec, what):
        """the first status for which cond(status) is true"""
        last = {}

        def one():
            try:
                s = self.status()
            except OSError:
                return None
            last.clear()
            last.update(s)
            return s if cond(s) else None
        try:
            return self.until(one, sec, what)
        except AssertionError as e:
            keys = ('num_channels', 'operating_mode', 'phase_state', 'channel_lag', 'channel_lag_state', 'noise_source',
                    'recovering', 'reconfiguring', 'cooldown_active', 'coherence_events', 'lag_no_peak')
            raise AssertionError('%s; the last status: %s' % (e, {k: last.get(k) for k in keys})) from None

    def wait_calibrated(self, n=None, sec=120):
        return self.wait(lambda s: calibrated(s) and (n is None or s['num_channels'] == n), sec,
                         'a finished calibration' + (' of %d channels' % n if n else ''))

    def drift(self, phase_deg):
        """the dongles' phases change; Check Calibration has to find it and recalibrate"""
        self.ctl(phase_deg=phase_deg)
        self.do('check_calibration')
        self.wait(lambda s: s['recovering'], 60, 'Check Calibration to find the drift and recalibrate')

    # --- 8091 ---
    def data(self):
        self.proc.check()
        return Data(self.data_port)


def calibrated(s):
    return (s.get('operating_mode') == 'coherent' and s.get('phase_state') == 4 and s.get('noise_source') is False and
            not s.get('recovering') and not s.get('reconfiguring') and not s.get('cooldown_active') and
            all(x in ('ref', 'converged') for x in s.get('channel_lag_state', ['?'])))


class Packet:
    """One 8091 packet (gr-krakensdr_v2/docs/heimdall_v2_data_protocol.md §1.4)."""

    def __init__(self, head, meta, body):
        _, self.channels, self.samples, self.word, self.noise, self.counter, self.group, self.retuning = head
        self.state, self.flags, self.missing = self.word & 0xFF, self.word & 0xFF00, self.word >> 16
        m = struct.unpack('<%df' % (2 * self.channels), meta)
        self.freq, self.gain = m[0::2], m[1::2]
        u = np.frombuffer(body, np.uint8).reshape(self.channels, self.samples, 2)
        self.u8 = u
        self._iq = None

    @property
    def iq(self):
        if self._iq is None:
            x = self.u8.astype(np.float32) - 127.5
            self._iq = (x[:, :, 0] + 1j * x[:, :, 1]) / 127.5
        return self._iq


class Data:
    """A client of 8091."""

    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=20)
        self.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        self.f = self.s.makefile('rb', 1 << 20)

    def _need(self, n):
        b = self.f.read(n)
        if len(b) != n:
            raise OSError('8091 closed')
        return b

    def packet(self):
        head = struct.unpack('>8I', self._need(32))
        if head[0] != MAGIC or not 1 <= head[1] <= 8 or not 1 <= head[2] <= 65536:
            raise AssertionError('8091: not a packet header: %s' % (['%08x' % x for x in head],))
        return Packet(head, self._need(8 * head[1]), self._need(2 * head[1] * head[2]))

    def find(self, cond, sec, what):
        """the first packet for which cond(packet) is true"""
        end, p = time.time() + sec, None
        while time.time() < end:
            p = self.packet()
            if cond(p):
                return p
        raise AssertionError('waited %d s for a packet with %s; the last: channels %d word %08x noise %d retuning %d freq %s' % (
            sec, what, p.channels, p.word, p.noise, p.retuning, p.freq))

    def close(self):
        self.f.close()
        self.s.close()

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()


def against_ref(iq):
    """(coherence 0..1, phase in degrees) of every channel against channel 0"""
    x = iq - iq.mean(axis=1, keepdims=True)
    pw = np.sqrt((np.abs(x) ** 2).mean(axis=1))
    c = (x * np.conj(x[0])).mean(axis=1) / (pw * pw[0] + 1e-12)
    return [(float(abs(v)), float(np.degrees(np.angle(v)))) for v in c]


def angdiff(a, b):
    return (a - b + 180) % 360 - 180


class Checks:
    """PASS / FAIL lines and the exit code tests/run.py wants."""

    def __init__(self):
        self.failed = self.passed = 0

    def __call__(self, name, ok, detail=''):
        self.passed += bool(ok)
        self.failed += not ok
        print('PASS ' + name if ok else 'FAIL %s: %s' % (name, str(detail).replace('\n', ' | ')), flush=True)
        return bool(ok)

    def group(self, name, fn, *a):
        """fn(*a); whatever it raises is one FAIL (with the end of a dead process's log)"""
        t0 = time.time()
        try:
            fn(*a)
        except Exception as e:
            import traceback
            where = traceback.extract_tb(e.__traceback__)
            at = [f for f in where if f.filename != os.path.abspath(__file__)][-1:]
            self(name, False, '%s%s' % (e if isinstance(e, (AssertionError, Died)) else repr(e),
                                        ' (%s:%d)' % (os.path.basename(at[0].filename), at[0].lineno) if at else ''))
            print(str(e), flush=True)
        print('     %s: %.1f s' % (name, time.time() - t0), flush=True)

    def side_by_side(self, groups):
        """groups: (name, fn, args...), each in its own thread"""
        ts = [threading.Thread(target=self.group, args=g) for g in groups]
        for t in ts:
            t.start()
        for t in ts:
            t.join()

    def exit(self):
        stop_all()
        print('%d checks, %d failed' % (self.passed + self.failed, self.failed))
        raise SystemExit(1 if self.failed else 0)


def aligned(h, what, check, n=None, sec=120, tol_deg=2.0, packets=12, coherent=0.95):
    """check: the array is calibrated, and really: in `packets` packets heimdall calls calibrated every
    channel carries the same signal in phase. (A machine too busy for real time makes heimdall lose the
    alignment, notice and recover - then, and only then, once more.) Returns the last packet."""
    for _ in range(4):
        s = h.wait_calibrated(n, sec)
        worst, ok, p = '', True, None
        with h.data() as d:
            for _ in range(packets):
                p = d.find(lambda p: p.state == 4 and not p.noise and not p.retuning, 60, 'state 4, noise off')
                got = against_ref(p.iq)
                if any(c < coherent or abs(deg) > tol_deg for c, deg in got):
                    ok, worst = False, ['%.3f / %.1f deg' % x for x in got]
        t = h.status()
        if ok or (t['coherence_events'] == s['coherence_events'] and calibrated(t)):
            break
    check(what, ok, 'coherence / phase against channel 0: %s' % (worst,))
    return p


def suite():
    """(OUT, port, Checks) of a suite on the rig; exits 77 where the rig can't run"""
    why = unsupported()
    if why:
        print('SKIP rig: ' + why)
        raise SystemExit(77)
    out = os.environ.get('KT_OUT') or os.path.join(ROOT, 'tests', 'out', 'by-hand')
    os.makedirs(out, exist_ok=True)
    return out, int(os.environ.get('KT_PORT', '36000')), Checks()
