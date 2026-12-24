"""A test receiver and a client that sends exactly the bytes it is told
(http.client and curl tidy paths and headers up). Also used by suites/inputs."""
import base64
import os
import select
import signal
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time

ROOT = os.environ.get('KT_ROOT') or os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
KDOA = os.path.join(ROOT, 'kraken_doa_v2')
sys.path.insert(0, os.path.join(KDOA, 'tools', 'pagetest'))
from stack import Stack  # noqa: E402

CTX = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
CTX.check_hostname = False
CTX.verify_mode = ssl.CERT_NONE   # (the test receiver's own new certificate)


class Answer:
    def __init__(self, status=0, headers=None, body=b'', raw=b'', closed=False):
        self.status, self.headers, self.body, self.raw, self.closed = status, headers or [], body, raw, closed

    def __getitem__(self, name):
        for k, v in self.headers:
            if k.lower() == name.lower():
                return v
        return None

    def __repr__(self):
        return 'HTTP %d %r' % (self.status, self.body[:80]) if self.status else 'no answer (%r)' % self.raw[:60]


def read_answer(s, method='GET', timeout=30):
    """One answer; status 0 when the connection ended (or nothing came) before one."""
    s.settimeout(timeout)
    buf = b''
    try:
        while b'\r\n\r\n' not in buf:
            d = s.recv(65536)
            if not d:
                return Answer(raw=buf, closed=True)
            buf += d
        head, body = buf.split(b'\r\n\r\n', 1)
        lines = head.decode('latin-1').split('\r\n')
        a = Answer(int(lines[0].split()[1]), [tuple(x.split(': ', 1)) if ': ' in x else (x, '') for x in lines[1:]], raw=buf)
        n = a['content-length']
        if method == 'HEAD' or a.status in (204, 304) or n is None and a['transfer-encoding'] is None:
            a.body = body
            return a
        if n is not None:
            parts, have = [body], len(body)
            while have < int(n):
                d = s.recv(1 << 18)
                if not d:
                    a.closed = True
                    break
                parts.append(d)
                have += len(d)
            a.body = b''.join(parts)
            return a
        while not body.endswith(b'0\r\n\r\n'):
            d = s.recv(1 << 18)
            if not d:
                a.closed = True
                break
            body += d
        out = b''
        while body:
            size, body = body.split(b'\r\n', 1)
            k = int(size, 16)
            if not k:
                break
            out += body[:k]
            body = body[k + 2:]
        a.body = out
        return a
    except (OSError, ssl.SSLError) as e:
        return Answer(raw=buf or str(e).encode(), closed=not isinstance(e, socket.timeout))


running = []


def stop_on_term():
    """The runner's time limit is a SIGTERM: the receivers (sessions of their own) end with this script."""
    before = signal.getsignal(signal.SIGTERM)

    def stop(*a):
        for r in list(running):
            r.stop()
        if callable(before):
            before(*a)      # (tests/rig's own)
        os._exit(143)
    signal.signal(signal.SIGTERM, stop)


class Rx(Stack):
    """A receiver without heimdall in <KT_OUT>/<name>."""

    def __init__(self, name, base, env=None, **kw):
        exe = os.environ.get('KT_RX_EXE') or os.path.join(KDOA, 'kraken_doa')
        super().__init__(os.path.join(os.environ['KT_OUT'], name), exe=exe, base=base, heimdall=kw.pop('heimdall', False),
                         name=('kt_' + name)[:15], env=env, **kw)
        self.cwd = os.path.join(self.scratch, 'run', 'cwd')

    def small_disk(self, mb):
        """Its folder on a disk of its own (a tmpfs of `mb` MB, in a user namespace: no root needed); before
        start(). Seen from here through /proc: self.cwd is right once it runs. False where that isn't allowed."""
        if subprocess.run(['unshare', '-rm', 'true'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode:
            return False
        with open(self.exe, 'rb') as f:   # (stack.py's own check, on the real executable: never the live ports)
            if b'KRAKEN_HEIMDALL_CONTROL_PORT' not in f.read():
                raise RuntimeError('%s has no port overrides' % self.exe)
        os.makedirs(self.scratch, exist_ok=True)
        exe, self.exe, real = self.exe, os.path.join(self.scratch, 'start.sh'), os.path.join(self.scratch, self.name)
        os.symlink(exe, real)
        os.makedirs(os.path.join(self.scratch, 'disk'), exist_ok=True)
        with open(self.exe, 'w') as f:
            f.write("#!/bin/sh\n# starts an executable that takes KRAKEN_HEIMDALL_CONTROL_PORT\nexec unshare -rm sh -c 'mount -t tmpfs -o size=%dm tmpfs \"$0\" && cp -a . \"$0\" && cd \"$0\" && exec \"$1\"' '%s' '%s'\n" % (
                mb, os.path.join(self.scratch, 'disk'), real))
        os.chmod(self.exe, 0o755)
        tree = os.path.dirname(exe)
        self.env = dict({'KRAKEN_PLUGIN_DIR': os.path.join(tree, 'plugins')}, **self.env)
        self.page = os.path.join(tree, 'kraken_doa.html')
        self.tmpfs = True
        return True

    def stop(self):
        ok = super().stop()
        if self in running:
            running.remove(self)
        return ok

    def start(self, sec=60):
        running.append(self)
        super().start(sec)
        if getattr(self, 'tmpfs', False):
            self.cwd = '/proc/%d/cwd' % self.state['pids']['receiver']
        return self

    def connect(self, port='web', tls=True):
        s = socket.create_connection(('127.0.0.1', self.ports[port]), timeout=30)
        return CTX.wrap_socket(s) if tls else s

    def head(self, method, path, headers=(), port='web', host=None, length=None):
        h = dict(headers)
        o = '%s %s HTTP/1.1\r\n' % (method, path)
        if host != '':
            o += 'Host: %s\r\n' % (host or 'localhost:%d' % self.ports[port])
        for k, v in h.items():
            o += '%s: %s\r\n' % (k, v)
        if length is not None:
            o += 'Content-Length: %s\r\n' % length
        return (o + '\r\n').encode('latin-1')

    def req(self, method, path, headers=(), body=None, port='web', tls=None, host=None, timeout=30):
        s = self.connect(port, tls if tls is not None else port == 'web')
        try:
            s.sendall(self.head(method, path, headers, port, host, None if body is None else len(body)) + (body or b''))
            return read_answer(s, method, timeout)
        except OSError as e:
            return Answer(raw=str(e).encode(), closed=True)
        finally:
            s.close()

    def get(self, path, headers=(), **kw):
        return self.req('GET', path, headers, **kw)

    def alive(self):
        """It runs, and a build with sanitizers (KT_RX_EXE=<executable> run.py ...) reported nothing."""
        if any(x in self.log() for x in ('runtime error: ', 'AddressSanitizer')):
            return False
        try:
            os.kill(self.state['pids']['receiver'], 0)
        except OSError:
            return False
        with open('/proc/%d/stat' % self.state['pids']['receiver']) as f:   # (a zombie is not alive)
            return f.read().rsplit(')', 1)[1].split()[0] != 'Z'

    def log(self):
        with open(os.path.join(self.scratch, 'run', 'rx.log'), errors='replace') as f:
            return f.read()


class Ws:
    """A WebSocket of a page: answers pings, keeps the text messages."""

    def __init__(self, rx, headers=(), host=None, token=None):
        self.s = rx.connect()
        self.mu = threading.Lock()
        h = {'Upgrade': 'websocket', 'Connection': 'Upgrade', 'Sec-WebSocket-Version': '13',
             'Sec-WebSocket-Key': base64.b64encode(os.urandom(16)).decode()}
        h.update(dict(headers))
        self.s.sendall(rx.head('GET', '/', h, 'web', host))
        self.s.settimeout(30)
        self.buf = b''
        while b'\r\n\r\n' not in self.buf:
            d = self.s.recv(65536)
            if not d:
                break
            self.buf += d
        self.status = int(self.buf.split()[1]) if self.buf else 0
        self.buf = self.buf.split(b'\r\n\r\n', 1)[-1]
        if self.status == 101 and token:
            self.send('AUTH:' + token)

    def send(self, text, opcode=1):
        b = text.encode() if isinstance(text, str) else text
        n = len(b)
        h = bytes([0x80 | opcode]) + (bytes([0x80 | n]) if n < 126 else b'\xfe' + struct.pack('>H', n) if n < 65536 else
                                      b'\xff' + struct.pack('>Q', n))
        with self.mu:
            self.s.sendall(h + b'\0\0\0\0' + b)   # (a mask of zeros)

    def _frame(self):
        """(opcode, payload) when the buffer holds a whole frame"""
        b = self.buf
        if len(b) < 2:
            return None
        n, at = b[1] & 127, 2
        if n >= 126:
            at = 4 if n == 126 else 10
            if len(b) < at:
                return None
            n = int.from_bytes(b[2:at], 'big')
        if len(b) < at + n:
            return None
        self.buf = b[at + n:]
        return b[0] & 15, b[at:at + n]

    def message(self, timeout=30):
        """The next (opcode, payload); None at the time limit."""
        end = time.time() + timeout
        while True:
            m = self._frame()
            if m:
                if m[0] == 9:
                    self.send(m[1], 10)
                return m
            # (a TLS socket is not for two threads at once: waited for without
            # the lock that send() takes too, read with it)
            if not self.s.pending() and not select.select([self.s], [], [], max(0, end - time.time()))[0]:
                return None
            with self.mu:
                self.s.settimeout(0.05)
                try:
                    d = self.s.recv(1 << 18)
                except (socket.timeout, ssl.SSLWantReadError):
                    continue   # (half a TLS record so far)
                finally:
                    self.s.settimeout(30)
            if not d:
                raise EOFError('closed')
            self.buf += d

    def wait_text(self, want, timeout=30):
        """The first text message `want` (a function) accepts, else None."""
        end = time.time() + timeout
        while time.time() < end:
            m = self.message(max(0.05, end - time.time()))
            if m is None:
                return None
            if m[0] == 8:
                raise EOFError('closed: %r' % m[1])
            if m[0] == 1 and want(m[1].decode('utf-8', 'replace')):
                return m[1].decode('utf-8', 'replace')
        return None

    def close(self):
        self.s.close()
