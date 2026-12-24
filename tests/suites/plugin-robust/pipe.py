"""Drives a decoder plugin through its live pipe (decoder --serve, kp::wire in
plugins/sdk/kraken_plugin.hpp) and checks everything it says against what the
SDK promises. The plugin sees exactly what kraken_doa would send it."""
import json
import math
import os
import re
import struct
import subprocess
import threading
import time

import numpy as np

SAMPLES, OPTION, RESET, VOICE_WANTED, SYNC, STATION, RF, SAMPLES_MC, SAMPLES_ARRAY = range(1, 10)
SECRETS, CAL, GAP, REALTIME = 10, 11, 12, 13
NAMES = {16: 'FACT', 17: 'EVENT', 18: 'VALID', 19: 'AUDIO', 20: 'VOICE_STATE', 21: 'FREQ_ERROR', 22: 'SYNC_DONE',
         23: 'MAP_POINT', 24: 'MAP_REMOVE', 25: 'TABLE_COLUMNS', 26: 'TABLE_ROW', 27: 'TABLE_REMOVE', 28: 'MESSAGE',
         29: 'RAW', 30: 'TALKER', 31: 'TALKER_END', 32: 'TABLE_KEEP', 33: 'TALKER_FORGET', 34: 'AUDIO_CHANNEL',
         35: 'SPATIAL', 36: 'PLOT', 37: 'TUNE', 38: 'TABLE_DETAIL', 39: 'SPATIAL_REMOVE', 40: 'VIDEO', 41: 'PLOT_EX',
         42: 'OPTION_CHOICES', 43: 'TRUNK_SYSTEM', 44: 'TRUNK_CHANNEL', 45: 'CONTROL_CHANNEL', 46: 'GRANT',
         47: 'GRANT_END', 48: 'CALL', 49: 'PRIVATE', 50: 'STREAM_KEEP', 51: 'OPTION_STATE'}
TEXTY = {16, 20, 23, 24, 25, 26, 27, 28, 29, 30, 33, 38, 42, 43, 44, 45, 46, 48}
SAN_ENV = {
    'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=0:exitcode=86:allocator_may_return_null=0:'
                    'max_allocation_size_mb=1500:handle_abort=1:detect_stack_use_after_return=0',
    'UBSAN_OPTIONS': 'print_stacktrace=1:exitcode=86',
    'TSAN_OPTIONS': 'exitcode=86:halt_on_error=0'}
NUMWORD = re.compile(r'(?<![A-Za-z0-9])[-+]?(nan|inf|infinity)(?![A-Za-z0-9])')


def info(exe):
    return json.loads(subprocess.check_output([exe, '--info']))


class Pipe:
    """One plugin process. bad = the promises it broke, as (kind, text)."""

    def __init__(self, exe, rate, plugin=None, stderr=None, check=True):
        self.plugin = plugin or info(exe)
        self.rate = float(rate)
        self.n = 0                # samples sent
        self.msgs = []            # (type, payload), audio and video as sizes only
        self.bad = []
        self.check = check
        self.hung = False
        self.rss = 0
        self.err_path = stderr or os.devnull
        with open(self.err_path, 'wb') as e:
            self.p = subprocess.Popen([exe, '--serve', '--rate', '%.10g' % rate], stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE, stderr=e, env=dict(os.environ, **SAN_ENV), bufsize=0)
        self.synced = threading.Event()
        self.cv = threading.Condition()
        self.done = 0
        self.sent = 0
        self.t = threading.Thread(target=self.reader, daemon=True)
        self.t.start()

    # --- to the plugin
    def send(self, kind, data=b''):
        try:
            b = memoryview(struct.pack('<II', kind, len(data)) + bytes(data))
            while b:
                b = b[self.p.stdin.write(b):]
            return True
        except (BrokenPipeError, ValueError, OSError):
            return False

    def option(self, k, v):
        return self.send(OPTION, ('%s=%s' % (k, v)).encode())

    def block(self, x, t0=None, gap=False):
        """x: complex64, (antennas, samples)."""
        x = np.ascontiguousarray(x)
        m, n = x.shape
        if self.plugin.get('array'):
            pk = max(1e-9, float(np.nanmax(np.abs(np.nan_to_num(x.view(np.float32), posinf=1, neginf=1))))) if n else 1.0
            sc = pk / 32000
            q = np.nan_to_num(x.T.copy().view(np.float32) / sc, posinf=32767, neginf=-32768)
            q = np.clip(np.rint(q), -32768, 32767).astype('<i2')
            d = struct.pack('<IIIfdd', m, n, int(gap), sc, self.rate, self.n / self.rate if t0 is None else t0)
            ok = self.send(SAMPLES_ARRAY, d + q.tobytes())
        elif self.plugin.get('multichannel') and m >= 2:
            q = np.nan_to_num(x.T.copy().view(np.float32) * 8192, posinf=32767, neginf=-32768)
            q = np.clip(np.rint(q), -32768, 32767).astype('<i2')
            ok = self.send(SAMPLES_MC, struct.pack('<I', m) + q.tobytes())
        else:
            ok = self.send(SAMPLES, x[0].astype('<c8').tobytes())
        self.n += n
        return ok

    def feed(self, x, sizes=None, pause=None):
        """x in blocks: 10 ms each, or an iterator of sizes. A block stays under the wire's 1 MB."""
        m, n = x.shape
        cap = (1 << 20) - 64
        cap = cap // (4 * m) if (self.plugin.get('array') or (self.plugin.get('multichannel') and m > 1)) else cap // 8
        std = max(1, min(cap, int(self.rate / 100)))
        i = 0
        k = 0
        while i < n:
            b = std if sizes is None else max(0, min(cap, next(sizes)))
            if not self.block(x[:, i:i + b]):
                return False
            i += b
            k += 1
            if k % 200 == 0:
                self.sample_rss()
        return True

    def sample_rss(self):
        try:
            with open('/proc/%d/statm' % self.p.pid) as f:
                self.rss = max(self.rss, int(f.read().split()[1]) * 4096)
        except (OSError, ValueError, IndexError):
            pass

    def cpu(self):
        try:
            with open('/proc/%d/stat' % self.p.pid) as f:
                w = f.read().rsplit(')', 1)[1].split()
            return (int(w[11]) + int(w[12])) / os.sysconf('SC_CLK_TCK')
        except (OSError, IndexError):
            return 0.0

    def sync(self, cpu_s):
        """Waits until everything sent is processed. A plugin that uses more
        than cpu_s seconds of CPU on it (not of the clock: the machine may be
        busy) or stops making progress for 5 minutes hangs."""
        self.sent += 1
        if not self.send(SYNC, struct.pack('<I', self.sent)):
            return False
        c0, t0, last = self.cpu(), time.monotonic(), self.cpu()
        with self.cv:
            while self.done < self.sent and self.p.poll() is None:
                self.cv.wait(0.5)
                c = self.cpu()
                if c > last + 0.05:
                    last, t0 = c, time.monotonic()
                if c - c0 > cpu_s or time.monotonic() - t0 > 300:
                    self.hung = True
                    break
        self.sample_rss()
        return self.done >= self.sent

    def close(self, cpu_s=60):
        """Ends the plugin; returns its exit code (0 = fine, 'hang')."""
        self.sync(cpu_s)
        self.cpu_used = self.cpu()
        if self.hung:
            self.p.kill()
        try:
            self.p.stdin.close()
        except OSError:
            pass
        try:
            rc = self.p.wait(timeout=300)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.hung = True
            rc = self.p.wait()
        self.t.join(timeout=30)
        return 'hang' if self.hung else rc

    # --- from the plugin
    def rd(self, n):
        out = bytearray()
        while len(out) < n:
            b = self.p.stdout.read(n - len(out))
            if not b:
                return None
            out += b
        return bytes(out)

    def reader(self):
        while True:
            h = self.rd(8)
            if h is None:
                break
            kind, size = struct.unpack('<II', h)
            if kind not in NAMES or size > 1 << 20:
                self.bad.append(('wire', 'message type %d, %d bytes' % (kind, size)))
                break
            p = self.rd(size) if size else b''
            if p is None:
                break
            if kind == 22:
                with self.cv:
                    self.done = struct.unpack('<I', p)[0]
                    self.cv.notify_all()
                continue
            if self.check:
                try:
                    self.judge(kind, p)
                except (ValueError, IndexError, struct.error, UnicodeDecodeError) as e:
                    self.bad.append(('wire', '%s %r: %r' % (NAMES[kind], p[:80], e)))
            self.msgs.append((kind, p if kind not in (19, 40) else struct.pack('<I', size)))
        with self.cv:
            self.cv.notify_all()

    def say(self, what, kind, p):
        if len(self.bad) < 200:
            self.bad.append((what, '%s %r' % (NAMES[kind], p[:240])))

    def judge(self, kind, p):
        def num(s, lo, hi, what):
            if s == b'':
                return None
            v = float(s)
            if not math.isfinite(v) or v < lo or v > hi:
                self.say('%s out of range' % what, kind, p)
            return v
        now = self.n / self.rate + 1.0      # (the block being sent)
        if kind in TEXTY or kind == 17:
            t = p[4:] if kind == 17 else p
            try:
                s = t.decode('utf-8')
            except UnicodeDecodeError:
                self.say('not UTF-8', kind, p)
                s = t.decode('utf-8', 'replace')
            if any((ord(c) < 32 and c not in '\0\n') or 127 <= ord(c) < 160 for c in s):
                self.say('control character', kind, p)
            if NUMWORD.search(s) and kind != 28:
                self.say('nan / inf in text', kind, p)
        f = p.split(b'\0')
        if kind == 16 and len(f) != 2:
            self.say('fields', kind, p)
        elif kind == 17:
            d = struct.unpack('<f', p[:4])[0]
            if not math.isfinite(d) or d < 0 or b'\0' in p[4:]:
                self.say('event', kind, p)
        elif kind == 18 and p:
            a, b = float(f[0]), float(f[1])
            if not (-60 <= a <= b <= now):
                self.say('valid span (now %.3f)' % now, kind, p)
        elif kind == 19:
            a = np.frombuffer(p, '<f4')
            if a.size and (not np.isfinite(a).all() or np.abs(a).max() > 20):
                self.say('audio', kind, b'peak %s' % str(np.abs(a).max()).encode())
        elif kind == 21:
            v = struct.unpack('<f', p)[0]
            if not math.isfinite(v) or abs(v) > self.rate / 2:
                self.say('freq_error', kind, str(v).encode())
        elif kind == 23:
            if len(f) != 10 or not f[0]:
                self.say('fields', kind, p)
            num(f[1], -90, 90, 'latitude')
            num(f[2], -180, 180, 'longitude')
            num(f[5], -180, 360, 'heading')
            num(f[6], -12000, 100000 if self.plugin['id'] != 'gnss' else 5e7, 'altitude')
            num(f[7], 0, 7500 if self.plugin['id'] != 'gnss' else 5e4, 'speed')
            num(f[8], 1, 7 * 86400, 'ttl')
        elif kind == 26 and not f[0]:
            self.say('row without a key', kind, p)
        elif kind == 30:
            a, b = float(f[2]), float(f[3])
            if not f[0] or not (-60 <= a <= b <= now):
                self.say('talker span (now %.3f)' % now, kind, p)
            if len(f) > 6:
                num(f[6], -self.rate / 2, self.rate / 2, 'talker offset')
                num(f[7], 0, 2 * self.rate, 'talker width')
                num(f[8], 0, 1e6, 'talker average')
            if len(f) > 11:
                num(f[9], -90, 90, 'latitude')
                num(f[10], -180, 180, 'longitude')
            if len(f) > 14 and not np.isfinite(np.array(f[14].split(b','), float)).all():
                self.say('talker covariance', kind, p)
        elif kind == 35:
            if not np.isfinite(np.array(f[10].split(b','), float)).all():
                self.say('covariance', kind, p)
        elif kind == 36:
            for v in f[3:8]:
                num(v, -1e30, 1e30, 'plot')
        elif kind == 37:
            num(p, 1e3, 6e9, 'tune')
        elif kind == 40:
            w, h, fmt, enc, ll = struct.unpack('<HHBBH', p[:8])
            if not w or not h or fmt > 1 or enc not in (0, 2) or (enc == 0 and len(p) != 8 + ll + w * h * (3 if fmt else 1)):
                self.say('picture', kind, p[:16])
        elif kind == 46:
            num(f[3], 1, 6e9, 'grant frequency')

    # --- what came
    def text(self):
        """The decoded content, one line per message, without audio / plots / pictures."""
        out = []
        for k, p in self.msgs:
            if k in (19, 21, 35, 36, 40, 41, 51, 50, 32, 49):
                continue
            out.append(NAMES[k] + ' ' + (p[4:] if k == 17 else p).decode('utf-8', 'backslashreplace').replace('\0', ' | '))
        return out

    def count(self, kind):
        return sum(1 for k, _ in self.msgs if k == kind)
