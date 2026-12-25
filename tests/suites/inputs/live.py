"""A receiver (and heimdall) with the network and the plugins against it.
Every group: start(PORT, check) with ports of its own; run.py runs them side by side."""
import json
import os
import random
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import threading
import time

import corpus as c
import rx

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'rig'))
try:
    import rig      # (here: it sets a signal handler, which only the main thread may)
except ImportError:
    rig = None
OUT = os.environ['KT_OUT']


def no_constant(name):
    raise ValueError('%s in JSON' % name)


def broken_json(text):
    """What is wrong with a message of the receiver, or None (plain text commands are none)."""
    if text[:1] not in '{[':
        return None
    try:
        json.loads(text, parse_constant=no_constant)
        return None
    except ValueError as e:
        return '%s: %s' % (e, text[max(0, getattr(e, 'pos', 0) - 60):getattr(e, 'pos', 0) + 60])


def rss_mb(r):
    with open('/proc/%d/status' % r.state['pids']['receiver']) as f:
        return next(int(x.split()[1]) for x in f if x.startswith('VmRSS')) >> 10


class Page:
    """A page that reads everything: the broken messages, and the last of each top-level key."""

    def __init__(self, r):
        self.w, self.bad, self.last, self.n, self.gone = rx.Ws(r), [], {}, 0, None
        self.t = threading.Thread(target=self._read, daemon=True)
        self.t.start()

    def _read(self):
        try:
            while True:
                m = self.w.message(5)
                if m and m[0] == 1:
                    try:
                        t = m[1].decode()
                    except UnicodeDecodeError as e:
                        self.bad.append(str(e))
                        continue
                    self.n += 1
                    b = broken_json(t)
                    if b:
                        self.bad.append(b)
                    elif t[:1] == '{':
                        self.last.update(json.loads(t))
        except (EOFError, OSError, ValueError) as e:
            self.gone = str(e)

    def close(self):
        # (the reader ends first: closed under it, it would go on with the number of
        # the closed socket - and read what belongs to the next connection)
        try:
            self.w.s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.t.join(30)
        self.w.close()

    def until(self, cond, sec):
        end = time.time() + sec
        while time.time() < end and not self.gone:
            if cond():
                return True
            time.sleep(0.1)
        return bool(cond())


MODES = ['badinfo', 'badtext', 'badcut', 'badgarbage', 'badlength', 'badhalf', 'badexit', 'badstderr', 'badnoread', 'badflood', 'badfuzz']


def plugins(port, check):
    """Decoders that print garbage, stop in the middle, never read, never stop writing or send random values."""
    d, marks = os.path.join(OUT, 'plugins'), os.path.join(OUT, 'marks')
    os.makedirs(marks)
    for m in MODES:
        os.makedirs(os.path.join(d, m, 'build'))
        shutil.copy(os.path.join(HERE, 'bad_plugin.py'), os.path.join(d, m, 'build', 'decoder'))
        os.chmod(os.path.join(d, m, 'build', 'decoder'), 0o755)

    def starts(m):
        try:
            return os.path.getsize(os.path.join(marks, m))
        except OSError:
            return 0
    r = rx.Rx('plug', port, heimdall=True, env={'KRAKEN_PLUGIN_DIR': d, 'KT_MARKS': marks, 'KT_FUZZ_S': '25', 'KT_SEED': '20261224'}).start(120)
    try:
        p = Page(r)
        for _ in range(7):
            p.w.send('ADD_DECIMATOR')
        run = [m for m in MODES if m != 'badcut']
        for part in (run[:5], run[5:]):
            end = time.time() + 60
            while not all(starts(m) for m in part) and time.time() < end:   # (sent again: the list of plugins is read after the start)
                for i, m in enumerate(part):
                    if not starts(m):
                        p.w.send('DIGITAL_MODE:%d:PLUGIN:%s' % (i, m))
                time.sleep(1)
            check('plugins: %s are started' % ', '.join(part), all(starts(m) for m in part), {m: starts(m) for m in part})
            if 'badhalf' in part:
                again = [m for m in ('badgarbage', 'badlength', 'badhalf') if m in part]
                check('plugins: one that ends or breaks the protocol is started again', p.until(lambda: all(starts(m) > 1 for m in again), 60),
                      {m: starts(m) for m in again})
        t0, a = time.time(), rss_mb(r)
        p.until(lambda: time.time() - t0 > 25, 30)   # (random reports for 25 s; a flood that never ends)
        b = rss_mb(r)
        check('plugins: one that never stops writing does not fill the memory', b < a + 600, '%d MB, then %d MB' % (a, b))
        check('plugins: one that ends at once is not started in a tight loop', starts('badexit') < 15, starts('badexit'))
        n = p.n
        check('plugins: the pages are still served', p.until(lambda: p.n > n + 5, 20) and not p.gone, (p.gone, p.n, n))
        check('plugins: every message to a page is valid JSON', not p.bad, '%d broken, %s' % (len(p.bad), p.bad[:3]))
        for i in range(8):
            p.w.send('DIGITAL_MODE:%d:OFF' % i)
        p.close()
        t0 = time.time()
        a = r.get('/manifest.webmanifest')
        check('plugins: a new page is served', a.status == 200, '%r after %.1f s' % (a, time.time() - t0))
        check('plugins: the receiver still runs', r.alive(), r.log()[-1500:])
    finally:
        check('plugins: the receiver stops', r.stop(), 'not within its time')


def children(r):
    """the command lines of the receiver's processes"""
    out = subprocess.run(['ps', '--ppid', str(r.state['pids']['receiver']), '-o', 'args='], stdout=subprocess.PIPE).stdout
    return out.decode(errors='replace')


def narrow(port, check):
    """The narrowest VFO into the decoder with the highest rate: 1 kHz made 2.4 MHz (it wrote past its buffer)."""
    r = rx.Rx('narrow', port, heimdall=True, env={'MALLOC_CHECK_': '3', 'MALLOC_PERTURB_': '165'}).start(120)
    try:
        p = Page(r)
        p.w.send('SET_DECIMATOR_BW_HZ:0:1000')
        p.w.send('DIGITAL_MODE:0:PLUGIN:adsb')
        on = p.until(lambda: 'adsb/build/decoder' in children(r), 30)
        t0 = time.time()
        p.until(lambda: time.time() - t0 > 12, 15)
        check('narrow: ADS-B on a 1 kHz VFO, the receiver goes on', on and not p.gone and r.alive(),
              'decoder started: %s, page gone: %s, log: %s' % (on, p.gone, r.log()[-400:]))
        p.close()
    finally:
        r.stop()


def serve(port, talk):
    """talk(socket) for every client, each in a thread, until the returned socket is closed."""
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', port))
    s.listen(20)

    def one(k):
        try:
            talk(k)
        except OSError:
            pass
        finally:
            k.close()

    def loop():
        while True:
            try:
                k, _ = s.accept()
            except OSError:
                return
            threading.Thread(target=one, args=(k,), daemon=True).start()
    threading.Thread(target=loop, daemon=True).start()
    return s


def packet(ch=5, n=4096, phase=2, noise=0, counter=0, freq=433e6, gain=30.0, body=None, **_):
    h = struct.pack('>8I', 0x4D434851, ch, n, phase, noise, counter, 0, 0)
    m = min(ch, 8)
    return h + struct.pack('<ff', freq, gain) * m + (bytes([128, 127]) * (min(n, 65536) * m) if body is None else body)


def stream(port, check):
    """A broken or hostile server in heimdall's place (8091 and 8092)."""
    nan, inf = float('nan'), float('inf')
    good = packet() * 20
    BAD = {
        'no channels': packet(ch=0), '9 channels': packet(ch=9), '2^32 - 1 channels': packet(ch=0xffffffff), 'no samples': packet(n=0),
        '65537 samples': packet(n=65537, body=b''), '2^32 - 1 samples': packet(n=0xffffffff, body=b''), 'one sample': packet(n=1) * 50,
        'a rate of channels that changes': b''.join(packet(ch=k, n=1000) for k in (1, 8, 2, 5, 3, 8, 1) * 6), 'every flag': b''.join(packet(phase=1 << k) for k in range(32)),
        'all flags': packet(phase=0xffffffff) * 5, 'NaN as the frequency': packet(freq=nan) * 5, 'an infinite frequency': packet(freq=inf) * 5,
        'a frequency below 0': packet(freq=-1e30) * 5, 'a frequency of 1e38': packet(freq=1e38) * 5, 'NaN as the gain': packet(gain=nan) * 5, 'a gain of 1e38': packet(gain=1e38) * 5,
        'a sweep without a plan': packet(phase=0x2802, n=2048) * 20, 'wideband scan': packet(phase=0x402) * 20,
        'garbage': os.urandom(300000), 'the magic word alone': b'MCHQ' * 20000, 'half a packet': packet()[:3000],
    }
    replies = [b'{' * 100000 + b'\n', b'{"type":"status","center_freq":1e999,"num_elements":-1,"mode":"<b>"}\n', b'x' * 3000000, b'{"status":"ok"', b'\0' * 1000, b'\n' * 1000,
               b'{"type":"status","data":{"center_freq":nan,"gain":[[[]]],"num_elements":1e30,"element_max":-5}}\n', b'[]\n', b'null\n', b'{"a":"' + b'\\u0000' * 100 + b'"}\n']
    r = rx.Rx('strm', port).start(120)
    srv, done, turn = [], [], [0]
    names = list(BAD)
    try:
        def data(s):
            s.settimeout(20)
            while turn[0] < len(names):
                i = turn[0]
                turn[0] += 1
                s.sendall(good + BAD[names[i]] + good)
                time.sleep(0.15)
                done.append(names[i])
                if names[i] in ('half a packet', 'garbage'):
                    return          # (the connection ends there: it connects again)
            while True:
                s.sendall(good)
                time.sleep(0.2)

        def control(s):
            for b in replies * 3:
                s.sendall(b)
                time.sleep(0.1)
        srv = [serve(r.ports['data'], data), serve(r.ports['control'], control)]
        p = Page(r)
        ok = p.until(lambda: len(done) >= len(names) or not r.alive(), 90)
        check('8091: every broken packet was sent and the receiver runs', ok and r.alive(), 'after %s: %s' % (done[-1:], r.log()[-1500:]))
        n = p.n
        check('8091: the pages go on', p.until(lambda: p.n > n + 20, 30), (p.n, n, p.gone))
        check('8091: every message to a page is valid JSON', not p.bad, '%d broken, %s' % (len(p.bad), p.bad[:3]))
        check('8091: the memory stays', rss_mb(r) < 3000, rss_mb(r))
        p.close()
    finally:
        for s in srv:
            s.close()
        check('8091: the receiver stops', r.stop(), 'not within its time')


def gps(port, check):
    """A gpsd that sends anything; then one that is right."""
    tpv = b'{"class":"TPV","mode":3,"lat":-36.812345,"lon":174.712345,"altMSL":12.5,"speed":13.1,"track":271.5}\n'
    talks = [b'x' * 3000000, b'\0' * 10000, b'{"class":"TPV","mode":3,"lat":1e999,"lon":nan}\n' * 100, b'{"class":"TPV","mode":3,"lat":"<b>","lon":[]}\n', b'{"class":"TPV"',
             os.urandom(100000), b'', b'\n' * 100000, b'{"class":"SKY","uSat":1e30,"satellites":[' + b'{"used":true},' * 50000 + b']}\n']
    r = rx.Rx('gps', port, env={'KRAKEN_API_TOKEN': ''}).start(120)
    left = list(talks)
    s = None
    try:
        def talk(k):
            k.settimeout(20)
            if left:
                k.sendall(left.pop(0))
                time.sleep(1.5)   # (long enough for a page to be told)
                return
            while True:
                k.sendall(tpv)
                time.sleep(0.5)
        s = serve(r.ports['gpsd'], talk)
        p = Page(r)
        p.w.send('LOCATION_SOURCE:gps')
        ok = p.until(lambda: not left and "-36.8123" in json.dumps(p.last), 150)
        check('gpsd: after every broken one a right position is used', ok, '%d not asked for yet; %s; %s' % (len(left), p.gone, json.dumps(p.last)[:300]))
        check('gpsd: every message to a page is valid JSON', not p.bad, p.bad[:3])
        check('gpsd: the receiver still runs', r.alive(), r.log()[-1500:])
        p.close()
    finally:
        if s:
            s.close()
        check('gpsd: the receiver stops', r.stop(), 'not within its time')


def heimdall(port, check):
    """heimdall's four ports and its settings file (the real heimdall on tests/rig's fake dongles)."""
    if not rig:
        return print('SKIP heimdall: no tests/rig in this checkout, or no numpy', flush=True)
    if rig.unsupported():
        return print('SKIP heimdall: ' + rig.unsupported(), flush=True)
    exe = rig.build(OUT)
    h = rig.Heimdall(exe, os.path.join(OUT, 'heimdall'), port)
    # a settings file with no right value in it
    with open(h.conf, 'wb') as f:
        for k in ('periodic_recal_minutes', 'center_freq', 'gain', 'num_elements', 'antenna_bias_tee_mask', 'sweep_first_center_hz', 'sweep_step_hz', 'sweep_steps',
                  'sweep_dwell_ms', 'sweep_tuners', 'tuner_freq0', 'tuner_gain7', 'tuner_freq99', 'forward_comp_ch0', 'forward_comp_ch99', 'operating_mode', 'station_callsign'):
            for v in (b'nan', b'-1', b'99999999999999999999999', b'../../../etc/passwd', b'"<b>\x01', b'', b'2147483647'):
                f.write(k.encode() + b'=' + v + b'\n')
        f.write(b'periodic_recal_enabled=1\n' + b'x' * 2000000 + b'\n' + os.urandom(100000))

    def tcp(p):
        return socket.create_connection(('127.0.0.1', p), timeout=20)

    def gone(s, sec=20):
        """the other end hung up (what it still sends is read)"""
        end = time.time() + sec
        try:
            while time.time() < end:
                s.settimeout(max(0.05, end - time.time()))
                if not s.recv(65536):
                    return True
            return False
        except socket.timeout:
            return False
        except OSError:
            return True

    def rss():
        with open('/proc/%d/status' % h.proc.p.pid) as f:
            return next(int(x.split()[1]) for x in f if x.startswith('VmRSS')) >> 10
    try:
        h.start()
        s = h.status()
        check('heimdall: starts with a settings file of wrong values', 1e6 < s['settings']['center_freq'] < 1.8e9 and 1 <= s['num_channels'] <= 8, s['settings'])
        gain = s['settings']['gain']
        h.do('set_gain', gain=20.7)
        h.wait(lambda s: abs(s['settings']['gain'] - 20.7) < .1, 30, 'the gain')
        evil = b'{"command":"set_gain","gain":7.7}\n'
        # --- 8092: what is no command
        for n, b in {'nested without end': b'{"a":' * 200000, 'a string without end': b'{"command":"' + b'x' * 1000000, 'garbage': os.urandom(300000), 'an endless line': b'x' * 1000000,
                     'numbers that are none': b'{"command":"set_frequency","frequency":1e999}\n{"command":"set_gain","gain":nan}\n{"command":"set_sweep","steps":-1e300}\n',
                     'nothing but newlines': b'\n' * 500000}.items():
            k = tcp(h.control)
            try:
                k.sendall(b)
            except OSError:
                pass   # (it hung up)
            k.close()
            check('8092 after %s' % n, h.status()['status'] == 'success', 'no answer')
        k = tcp(h.control)      # one command, byte by byte
        for i in range(len(b'{"command":"get_status"}\n')):
            k.sendall(b'{"command":"get_status"}\n'[i:i + 1])
            time.sleep(0.005)
        got, end = b'', time.time() + 20
        k.settimeout(20)
        while b'"status":"success"' not in got.replace(b' ', b'') and time.time() < end:
            got += k.recv(65536)
        check('8092 answers a command that comes byte by byte', b'success' in got, got[:200])
        k.close()
        # --- 8092: a web page may not send commands
        first = b'POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 40\r\n\r\n'
        k = tcp(h.control)
        k.sendall(first + evil)
        check('8092 hangs up on an HTTP request', gone(k), 'still open')
        for n in (65537, 66000, 66560):   # (the kept bytes were dropped at the first read past 65536: "HTTP/" sat on the cut)
            k = tcp(h.control)
            try:
                k.sendall(b'POST /' + b'a' * (n - 9) + b' HT')
                time.sleep(2)     # (read by then; a slower machine only makes this check weaker)
                k.sendall(b'TP/1.1\r\nHost: x\r\n\r\n' + evil)
                gone(k, 1)
            except OSError:
                pass
            k.close()
        g = h.status()['settings']['gain']
        check('8092 runs no command of an HTTP request, however long its first line', abs(g - 20.7) < .1, 'the gain is %s' % g)
        # --- 8092: clients that don't read, and too many
        a, slow = rss(), tcp(h.control)
        slow.setblocking(False)
        sent = 0
        for _ in range(3000):
            try:
                sent += slow.send(b'{"command":"get_status"}\n' * 100)
            except BlockingIOError:
                time.sleep(0.001)
            except OSError:
                break
        check('8092: a client that never reads costs no memory', rss() < a + 100 and h.status()['status'] == 'success', '%d MB, then %d MB' % (a, rss()))
        slow.close()
        many = []
        for _ in range(60):
            try:
                many.append(tcp(h.control))
            except OSError:
                break
        for k in many:
            k.close()
        h.hang_up()
        check('8092: free again after 60 connections at once', h.wait(lambda s: True, 30, 'an answer')['status'] == 'success', '')
        # --- 1234, 8091: whatever a client says there
        ks = [tcp(h.rtl_tcp), tcp(h.data_port), tcp(h.data_port)]
        for k in ks:
            try:
                k.sendall(os.urandom(200000))
            except OSError:
                pass
        with h.data() as d:
            check('8091 goes on beside clients that send garbage and read nothing', d.packet().channels == 5, '')
        for k in ks:
            k.close()

        # --- 8070
        class Web(rx.Rx):
            def __init__(self):
                self.state = {'ports': {'web': h.web}}

            def connect(self, port='web', tls=False):
                return tcp(h.web)
        w = Web()

        def req(m, p, hd=(), body=None, host=None):
            return w.req(m, p, hd, body, tls=False, host=host)
        check('8070 serves the page', b'<html' in req('GET', '/').body, req('GET', '/'))
        s2p = b'# MHz S DB R 50\n400 0 0 0 0 0 0 0 0\n500 0 0 0 0 0 0 0 0\n'
        names = ['..%2fx.s2p', '%2e%2e%2fx.s2p', '..%5cx.s2p', '%2fetc%2fx.s2p', 'x.conf', '.s2p', 'a%00.s2p', 'a%0a.s2p', '', '..%252fx.s2p']
        r = [req('POST', '/s2p_upload?name=' + n, body=s2p) for n in names]
        check('8070: no calibration file is written under a bad name', all(x.status == 400 or n == '..%252fx.s2p' and x.status == 200 for n, x in zip(names, r)) and
              not [f for f in os.listdir(OUT) + os.listdir(h.run) if f.endswith('.s2p')], list(zip(names, r)))
        r = [req('POST', '/s2p_delete?name=' + n, body=b'') for n in ('..%2fheimdall_settings.conf', 'heimdall_settings.conf', '..%2f..%2fcorpus')]
        check('8070: no other file is deleted', all(x.status == 400 for x in r) and os.path.exists(h.conf), r)
        check('8070: an upload past 8 MB is refused', req('POST', '/s2p_upload?name=big.s2p', body=b' ' * (9 << 20)).status == 400, '')
        for n, hd, host in (('of another site', {'Origin': 'http://evil.example'}, None), ('without an origin', {'Origin': 'null'}, None), ('under a foreign name', {}, 'evil.example')):
            check('8070: an upload %s is refused' % n, req('POST', '/s2p_upload?name=x.s2p', hd, s2p, host).status == 403, '')
            p = rx.Ws(w, hd, host)
            check('8070: a WebSocket %s is refused' % n, p.status == 403, p.status)
            p.close()
        p = rx.Ws(w)
        for v in ('', 'nan', '-1', '1e999', '99999999999999999999999', ',,,,,', 'a' * 10000, '\0', '-2147483649', '{}'):
            for k in ('SDR_SETTINGS:', 'NUM_ELEMENTS:', 'RTL_TCP_CHANNEL:', 'ANT_BIAS_MASK:', 'PERIODIC_RECAL_PERIOD:', 'FWD_COMP_FILE:', ''):
                p.send(k + v)
                p.send(k + '0:' + v)
        p.send(os.urandom(5000), 2)
        p.send(b'\xff\xfe' * 100)
        check('8070: still there after wrong values for every command', p.wait_text(lambda m: True, 20) is not None and req('GET', '/s2p_files').status == 200 and
              h.status()['status'] == 'success', 'no')
        p.close()
        p = rx.Ws(w)
        p.send('x' * 100000)     # (more than a message may have)
        check('8070 hangs up on a message past the limit', gone(p.s), 'still open')
        p.close()
        h.proc.check()
    except (rig.Died, AssertionError, OSError) as e:
        check('heimdall runs through', False, str(e)[-1500:])
    finally:
        code = h.stop()
        check('heimdall ends when told to', code == 0, 'exit code %s: %s' % (code, h.log_text()[-600:]))


def disk(port, check):
    """A disk that runs full while the receiver works, and has room again."""
    r = rx.Rx('disk', port, heimdall=True)
    if not r.small_disk(40):
        return print('SKIP disk: no user namespaces here (unshare -rm)', flush=True)
    r.start(120)

    def on_disk(name):
        """the file, if it is there and whole"""
        try:
            with open(os.path.join(r.cwd, name)) as f:
                return json.load(f)
        except (OSError, ValueError):
            return {}

    def settings(n):
        return on_disk('doa_settings.json').get('log_interval_sec') == n

    def freqs():
        return [f['name'] for f in on_disk('saved_frequencies.json').get('frequencies', [])]
    try:
        p = Page(r)
        p.w.send('LOG_INTERVAL:3')
        p.w.send('SF_SET:{"id":"kt1","name":"before","hz":433000000}')
        p.w.send('LOG_FILE:kt_log')
        p.w.send('LOG_START')
        check('full disk: before it, a setting and a frequency are saved', p.until(lambda: settings(3) and freqs() == ['before'], 30),
              (on_disk('doa_settings.json').get('log_interval_sec'), freqs()))
        fill = os.path.join(r.cwd, 'fill')
        with open(fill, 'wb', 0) as f:
            for n in (1 << 20, 4096, 1):
                try:
                    while True:
                        f.write(bytes(n))
                except OSError:
                    pass
        p.w.send('LOG_INTERVAL:4')
        p.w.send('SF_SET:{"id":"kt2","name":"while full","hz":434000000}')
        check('full disk: the receiver says that it could not save', p.until(lambda: 'could not save doa_settings.json' in r.log(), 30), r.log()[-800:])
        check('full disk: the saved settings and frequencies stay whole', settings(3) and freqs() == ['before'], (on_disk('doa_settings.json').get('log_interval_sec'), freqs()))
        b = c.archive('full', samples=60000)
        for path, h in (('/recording_upload/full.sigmf', {}), ('/maptiles_upload/full.mbtiles', {'X-Kraken-Offmap': '1'}), ('/roads_upload/full.osm.pbf', {'X-Kraken-Offmap': '1'})):
            a = r.req('POST', path, h, b)
            check('full disk: %s is refused' % path.split('/')[1], a.status in (400, 413, 415, 422, 507), a)
        n = p.n
        check('full disk: the pages go on', p.until(lambda: p.n > n + 20, 30) and r.get('/manifest.webmanifest').status == 200, (p.n, n, p.gone))
        n = len(r.log())
        t0 = time.time()
        p.until(lambda: time.time() - t0 > 5, 6)
        check('full disk: the log is not flooded', len(r.log()) - n < 20000, '%d bytes in 5 s: %s' % (len(r.log()) - n, r.log()[-600:]))
        os.remove(fill)
        p.w.send('LOG_INTERVAL:5')
        p.w.send('SF_SET:{"id":"kt3","name":"after","hz":435000000}')
        check('room again: the settings and all three frequencies are saved', p.until(lambda: settings(5) and sorted(freqs()) == ['after', 'before', 'while full'], 30), (on_disk('doa_settings.json').get('log_interval_sec'), freqs()))
        left = [os.path.join(d, f) for d, _, fs in os.walk(r.cwd) for f in fs if '.upload' in f or f.endswith('.part')]
        check('full disk: no half upload is left', not left, left)
        check('full disk: the receiver still runs', r.alive() and not p.bad, (p.bad[:2], r.log()[-1500:]))
        p.close()
    finally:
        check('full disk: the receiver stops', r.stop(), 'not within its time')


def mbtiles(path, how):
    """A map file; how: what is wrong with it."""
    png = b'\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\1\0\0\0\1\0\x08\6\0\0\0' + bytes(200)
    if os.path.exists(path):
        os.remove(path)
    db = sqlite3.connect(path)
    db.execute('PRAGMA page_size=1024')
    db.execute('CREATE TABLE metadata (name text, value text)')
    meta = {'name': 'Map', 'format': 'png', 'minzoom': '0', 'maxzoom': '3', 'bounds': '-180,-85,180,85'}
    if how == 'metadata of the wrong kind':
        meta = {'name': '<img src=x onerror=alert(1)>"\x01\u202e' + 'n' * 100000, 'format': 'exe', 'minzoom': '1e999', 'maxzoom': '-5', 'bounds': 'nan,inf,<b>,', 'json': '[' * 50000}
    db.executemany('INSERT INTO metadata VALUES (?,?)', list(meta.items()))
    if how == 'tiles without end':
        db.execute("CREATE VIEW tiles AS WITH RECURSIVE t(n) AS (SELECT 0 UNION ALL SELECT n+1 FROM t) SELECT n%20 AS zoom_level, n AS tile_column, n AS tile_row, x'00' AS tile_data FROM t")
    elif how == 'a view that needs a function':
        db.execute("CREATE VIEW tiles AS SELECT 0 AS zoom_level, 0 AS tile_column, 0 AS tile_row, zeroblob(1000000000) AS tile_data")
    else:
        db.execute('CREATE TABLE tiles (zoom_level integer, tile_column integer, tile_row integer, tile_data blob)')
        rows = [(z, x, y, png) for z in range(4) for x in range(1 << z) for y in range(1 << z)]
        if how == 'tiles of the wrong kind':
            rows += [(-1, 0, 0, png), (99, 0, 0, png), (1, 1 << 40, -7, png), ('x', None, 1.5, 'text'), (None, None, None, None), (2, 1, 1, b''), (3, 0, 0, bytes(5000000))]
        db.executemany('INSERT INTO tiles VALUES (?,?,?,?)', rows)
        db.execute('CREATE UNIQUE INDEX i ON tiles (zoom_level, tile_column, tile_row)' if how != 'tiles of the wrong kind' else 'CREATE INDEX i ON tiles (zoom_level)')
    if how == 'a trigger':
        db.execute("CREATE TRIGGER t AFTER INSERT ON tiles BEGIN DELETE FROM tiles; END")
    db.commit()
    db.close()
    b = open(path, 'rb').read()
    if how == 'cut in the middle':
        b = b[:len(b) // 2]
    elif how == 'damaged pages':
        r = random.Random(7)
        b = bytearray(b)
        for _ in range(len(b) // 100):
            b[r.randrange(1024, len(b))] = r.randrange(256)
        b = bytes(b)
    return b


def maps(port, check):
    """Map files, road data and recordings with something wrong, uploaded to a receiver."""
    r = rx.Rx('maps', port, env={'KRAKEN_ROADS_CATALOG': 'https://127.0.0.1:1/none.json'}).start(120)
    om = {'X-Kraken-Offmap': '1'}
    try:
        p = Page(r)
        for how in ('', 'metadata of the wrong kind', 'tiles of the wrong kind', 'tiles without end', 'a view that needs a function', 'a trigger', 'cut in the middle', 'damaged pages'):
            b = mbtiles(os.path.join(OUT, 'maps', 'x.mbtiles'), how)
            t0 = time.time()
            a = r.req('POST', '/maptiles_upload/%s.mbtiles' % (how.replace(' ', '-') or 'good'), om, b, timeout=120)
            good = a.status == 200 if how in ('', 'a trigger') else a.status == 200 or 400 <= a.status < 500
            check('a map file%s: %s' % (' with ' + how if how else '', 'is taken' if how == '' else 'is answered'), good, '%r after %.0f s' % (a, time.time() - t0))
        for n, b in {'an extract': c.pbf(), 'an extract with nothing after the head': c.pbf()[:120], 'an extract cut short': c.pbf()[:-100], 'an extract of garbage': c.pbf()[:200] + os.urandom(100000)}.items():
            a = r.req('POST', '/roads_upload/%s.osm.pbf' % n.replace(' ', '-'), om, b, timeout=120)
            check('road data, %s: is answered' % n, a.status == 200 if n == 'an extract' else 200 <= a.status < 500 and a.status != 0, a)
        for n, b in cases_of_recordings().items():
            a = r.req('POST', '/recording_upload/%s.sigmf' % n.replace(' ', '-'), {}, b, timeout=120)
            # (an archive is kept as it is, never unpacked: names in it that climb have no effect)
            check('a recording, %s: is %s' % (n, 'only stored' if 'climb' in n else 'refused'), a.status == 200 if 'climb' in n else a.status in (400, 415, 422), a)
        out = [f for d, _, fs in os.walk(r.scratch) for f in fs if f.startswith('x.sigmf')]
        check('a recording, names that climb: nothing is written by them', not out, out)
        p.w.send('GET_OFFMAP')
        n = p.n
        check('uploads: the pages go on', p.until(lambda: p.n > n, 30) and not p.gone, (p.gone, p.n, n))
        check('uploads: every message to a page is valid JSON', not p.bad, p.bad[:3])
        end = time.time() + 60
        left = ['?']
        while left and time.time() < end:       # (an import that still runs has its own)
            left = [os.path.join(d, f) for d, _, fs in os.walk(r.cwd) for f in fs if '.upload' in f or f.endswith('.part')]
            time.sleep(0.2)
        check('uploads: nothing half done stays', not left, left)
        check('uploads: the receiver still runs', r.alive(), r.log()[-1500:])
        p.close()
    finally:
        check('uploads: the receiver stops', r.stop(), 'not within its time')


def cases_of_recordings():
    return {'an endless archive': c.pax(size=2 ** 64 - 1536) + c.member('a', b'x') + c.archive(), 'numbers no integer holds': c.archive(**{'core:num_channels': 1e300}),
            'no archive': os.urandom(5000), 'names that climb': c.member('../../x.sigmf-meta', c.meta()) + c.member('../../x.sigmf-data', b'x' * 600) + c.END,
            'an archive cut short': c.archive()[:-3000]}


GROUPS = {'maps': maps, 'disk': disk, 'plugins': plugins, 'stream': stream, 'gps': gps, 'heimdall': heimdall, 'narrow': narrow}
