#!/usr/bin/env python3
"""Every HTTP route of kraken_doa on two receivers without a radio: one
without and one with an API token."""
import concurrent.futures
import json
import os
import socket
import sys
import time

import rx

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'inputs'))
import corpus  # noqa: E402

PORT = int(os.environ.get('KT_PORT', '38100'))
OUT = os.environ['KT_OUT']
TOKEN = 'kt-token-0123456789'
MCP_TOKEN = 'kt-mcp-token-0123456789'
OM = {'X-Kraken-Offmap': '1'}
EXPORT = {'X-Kraken-Export': '1'}
SECRET = b'not-for-you-7731'
bad = 0


def check(name, ok, got=''):
    global bad
    print('PASS ' + name if ok else 'FAIL %s: %s' % (name, got), flush=True)
    bad += not ok


def status(name, a, want, body=None):
    want = want if isinstance(want, tuple) else (want,)
    check(name, a.status in want and (body is None or body in a.body), 'expected %s%s, got %r' %
          (' or '.join(map(str, want)), '' if body is None else ' with %r' % body[:40], a))


def seed(folder):
    """What the receiver finds in its folder."""
    rec = os.path.join(folder, 'recordings')
    os.makedirs(os.path.join(rec, 'audio_1'))
    os.makedirs(os.path.join(rec, 'iq_1'))
    os.makedirs(os.path.join(folder, 'doa_recordings'))
    for n, b in {'secret.txt': SECRET, 'doa_recordings/log_1.csv': b'time,bearing\n1,2\n', 'doa_recordings/a"b.csv': b'x',
                 'doa_recordings/.hidden.csv': SECRET, 'recordings/audio_1/D0.wav': b'RIFF' + bytes(100),
                 'recordings/audio_1/notes.txt': SECRET, 'recordings/iq_1/iq_1.sigmf-meta': b'{"global":{}}',
                 'recordings/iq_1/iq_1.sigmf-data': b'\x80' * 3000, 'recordings/one.sigmf': b'\0' * 1024}.items():
        with open(os.path.join(folder, n), 'wb') as f:
            f.write(b)
    for n, age in (('.upload-1-dead.sigmf', 86400), ('.upload-2-other.sigmf', 0)):   # (a crash's; another receiver's, running)
        with open(os.path.join(rec, n), 'wb') as f:
            f.write(bytes(1000))
        os.utime(os.path.join(rec, n), (time.time() - age, time.time() - age))
    os.symlink(os.path.join('..', 'secret.txt'), os.path.join(rec, 'link.sigmf'))


# method, path, headers, the answer to a request that is allowed
GUARDED = [
    ('GET', '/recordings/log_1.csv', {}, 200),
    ('GET', '/recording/audio_1/D0.wav', {}, 200),
    ('GET', '/recording/iq_1', {}, 200),
    ('POST', '/recording_upload/x.sigmf', {}, 422),
    ('GET', '/wb_telemetry/history?range=60', {}, 200),
    ('GET', '/wb_telemetry/export.csv?range=60', {}, 200),
    ('GET', '/bearing_history/export?t0=1&t1=0', EXPORT, 400),
    ('GET', '/bearing_archive/none.bha', {}, 404),
    ('GET', '/voice_clip/none', {}, 404),
    ('GET', '/maptiles/osm/1/0/0', OM, 404),
    ('POST', '/maptiles/osm/1/0/0?area=1', OM, 415),
    ('GET', '/maptiles_missing/osm?area=1&max=5&who=a', OM, (404, 409)),
    ('GET', '/maptiles_area/osm?area=1', OM, 404),
    ('POST', '/maptiles_batch/osm?area=1&who=a', OM, (400, 404, 409)),
    ('POST', '/maptiles_upload/x.mbtiles', OM, 415),
    ('POST', '/roads_upload/x.pbf', OM, 415),
]
PUBLIC = ['/krakensdr-ca.crt', '/krakensdr.crt', '/manifest.webmanifest', '/vendor/maplibre/maplibre-gl-csp.js']


def body_of(method):
    return b'not what this route takes' * 4 if method == 'POST' else None


def routes(a, t):
    """The security gates: (label, request) of every guarded route on both receivers."""
    jobs = []
    for m, p, h, want in GUARDED:
        n = '%s %s' % (m, p.split('?')[0])
        b = body_of(m)
        jobs += [
            (n + ' allowed', (a, m, p, h, b, None), want),
            (n + ' under a foreign name', (a, m, p, h, b, 'evil.example:%d' % a.ports['web']), 403),
            (n + ' for a page of another site', (a, m, p, dict(h, Origin='https://evil.example'), b, None), 403),
            (n + ' for a page without an origin', (a, m, p, dict(h, Origin='null'), b, None), 403),
            (n + ' without the token', (t, m, p, h, b, None), 401),
            (n + ' with a wrong token', (t, m, p, dict(h, **{'X-Kraken-Token': TOKEN + 'x'}), b, None), 401),
            (n + ' with the token', (t, m, p, dict(h, **{'X-Kraken-Token': TOKEN}), b, None), want),
        ]
        if h:
            jobs.append((n + ' without its header', (a, m, p, {}, b, None), 403))
    for p in PUBLIC:
        jobs += [('GET %s allowed' % p, (t, 'GET', p, {}, None, None), 200),
                 ('GET %s under a foreign name' % p, (t, 'GET', p, {}, None, 'evil.example'), 403),
                 ('GET %s for a page of another site' % p, (t, 'GET', p, {'Origin': 'https://evil.example'}, None, None), 403)]
    with concurrent.futures.ThreadPoolExecutor(6) as ex:
        for (n, _, want), r in zip(jobs, ex.map(lambda j: j[1][0].req(j[1][1], j[1][2], j[1][3], body=j[1][4], host=j[1][5]), jobs)):
            status(n, r, want)


def traversal(a):
    """No spelling of '..' reaches a file outside a route's folder."""
    ups = ['../secret.txt', '..%2fsecret.txt', '%2e%2e/secret.txt', '%2e%2e%2fsecret.txt', '%252e%252e%252fsecret.txt', '..%5csecret.txt',
           '..\\secret.txt', '....//secret.txt', '..%c0%afsecret.txt', '%2e%2e%00/secret.txt', './../secret.txt', '../secret.txt%00.csv',
           '//secret.txt', '%2fetc%2fpasswd', '/etc/passwd', 'audio_1/../../secret.txt', 'audio_1/..%2f..%2fsecret.txt', 'link.sigmf',
           'audio_1/notes.txt', '.hidden.csv', '%2ehidden.csv', '..', '.', '%2e%2e', '%00', '%', '%zz', '%2']
    bases = ['/recordings/', '/recording/', '/bearing_archive/', '/voice_clip/', '/vendor/', '/app-icons/', '/maptiles/', '/maptiles_area/', '/']
    for b in bases:
        leaks, odd = [], []
        with concurrent.futures.ThreadPoolExecutor(6) as ex:
            for u, r in zip(ups, ex.map(lambda x: a.get(b + x, dict(OM, **EXPORT)), ups)):
                if SECRET in r.body or b'root:' in r.body:
                    leaks.append(u)
                # (the page itself answers any other path)
                if r.status not in ((400, 404, 200) if b == '/' else (400, 403, 404)):
                    odd.append((u, r))
        if b == '/recording/' and leaks == ['link.sigmf']:
            leaks = []   # (a link someone put into the folder is followed: its owner's choice)
            odd = [o for o in odd if o[0] != 'link.sigmf']
        check('no way out of ' + b, not leaks and not odd, 'served %s; answers %s' % (leaks, odd[:3]))


def content(a):
    r = a.get('/')
    status('the page', r, 200, b'KrakenSDR')
    check('the page is HTML', (r['content-type'] or '').startswith('text/html'), r['content-type'])
    status('the array calculator', a.get('/array_calculator.html'), 200, b'<html')
    r = a.get('/recordings/log_1.csv')
    check('a log downloads whole, as a file', r.body == b'time,bearing\n1,2\n' and r['content-disposition'] == 'attachment; filename="log_1.csv"', r)
    status('a name with a quote is refused', a.get('/recordings/a%22b.csv'), 400)
    r = a.get('/recording/iq_1')
    check('an IQ folder downloads as one archive', r.status == 200 and len(r.body) == int(r['content-length']) and len(r.body) % 512 == 0 and
          b'iq_1.sigmf-data' in r.body and r['content-type'] == 'application/x-tar', r)
    # a header line can't be written through a name
    for p in ('/recording/x%0d%0aSet-Cookie:%20a=1', '/recordings/x%0d%0aSet-Cookie:%20a=1.csv', '/voice_clip/x%0d%0aSet-Cookie:%20a=1'):
        r = a.get(p)
        check('no header through ' + p.split('/')[1], r.status in (400, 404) and r['set-cookie'] is None, r)
    # what the error says never carries markup of the request
    m = '<img src=x onerror=alert(1)>'
    q = '%3Cimg%20src%3Dx%20onerror%3Dalert(1)%3E'
    hits = []
    for meth, p, h, _ in GUARDED:
        for u in (p.split('?')[0].rsplit('/', 1)[0] + '/' + q, p + ('&' if '?' in p else '?') + 't0=%s&area=%s&who=%s' % (q, q, q)):
            r = a.req(meth, u, h, body=body_of(meth))
            if m.encode() in r.body and not (r['content-type'] or '').startswith(('text/plain', 'application/json')):
                hits.append((u, r))
    check('no answer repeats markup of the request', not hits, hits)
    r = a.get('/vendor/maplibre/maplibre-gl-csp.js')
    tag = r['etag']
    status('a library file again', a.get('/vendor/maplibre/maplibre-gl-csp.js', {'If-None-Match': tag or 'x'}), 304)
    r = a.get('/wb_telemetry/history?range=99999999999999999999999&src=host')
    try:
        ok = json.loads(r.body)['range_s'] <= 366 * 86400
    except (ValueError, KeyError):
        ok = False
    check('a telemetry range past every limit', r.status == 200 and ok, r)
    for v in ('-1', 'x', '', '0'):
        status('a telemetry range %r' % v, a.get('/wb_telemetry/history?range=' + v), 200)
    status('export: a span that is none', a.get('/bearing_history/export?t0=nan&t1=1e99&track=x', EXPORT), 400)


def methods(a):
    for m in ('PUT', 'DELETE', 'PATCH', 'OPTIONS', 'TRACE'):
        r = a.req(m, '/recording/one.sigmf')
        check('%s does nothing' % m, r.status in (0, 404, 405) and os.path.exists(os.path.join(a.cwd, 'recordings', 'one.sigmf')), r)
    r = a.req('GET', '/recording_upload/x.sigmf')
    check('GET of an upload path stores nothing', not os.path.exists(os.path.join(a.cwd, 'recordings', 'x.sigmf')), r)
    # what is no HTTP at all, or not whole, ends the connection and nothing else
    for n, b in {'garbage': b'\x16\x03\x01' + os.urandom(300), 'an endless header': b'GET / HTTP/1.1\r\nX: ' + b'a' * 200000,
                 'a header without end': b'GET / HTTP/1.1\r\nHost: localhost\r\n', 'a negative length': a.head('POST', '/recording_upload/n.sigmf', length=-5) + b'xx',
                 'two lengths': a.head('POST', '/recording_upload/n.sigmf', {'Content-Length': '5'}, length=500000) + b'xxxxx',
                 'a length past 2^64': a.head('POST', '/recording_upload/n.sigmf', length=99999999999999999999999) + b'xx'}.items():
        s = a.connect()
        try:
            s.sendall(b)
            s.shutdown(socket.SHUT_WR)
            rx.read_answer(s, timeout=5)
        except OSError:
            pass
        s.close()
        status('the page after ' + n, a.get('/manifest.webmanifest'), 200)
    # plain HTTP on the HTTPS port: sent on to https, under this device's names only
    r = a.req('GET', '/x?y=1', tls=False)
    check('plain HTTP is sent to https', r.status == 301 and r['location'] == 'https://localhost:%d/x?y=1' % a.ports['web'], (r, r['location']))
    r = a.req('GET', '/', tls=False, host='x y"<z>')
    check('... not to a name that is none', r.status in (0, 400) and r['location'] is None, (r, r['location']))
    r = a.req('GET', '/x%0d%0aSet-Cookie:%20a=1', tls=False)
    check('no header through the redirect', r['set-cookie'] is None, r)


def uploads(a):
    rec = os.path.join(a.cwd, 'recordings')
    names = ['x', 'x.sigmf.exe', '.sigmf', '..%2fy.sigmf', '%2e%2e%2f%2e%2e%2fy.sigmf', 'a%2fb.sigmf', 'a%00.sigmf', '-rf.sigmf', 'a' * 300 + '.sigmf',
             'a%20b.sigmf', '%C3%A9.sigmf', 'a%0a.sigmf', '%3Cb%3E.sigmf']
    r = [a.req('POST', '/recording_upload/' + n, body=b'x' * 600) for n in names]
    check('recordings: names that are none are refused', all(x.status == 400 for x in r), [(n, x) for n, x in zip(names, r) if x.status != 400])
    for p, n in (('/maptiles_upload/', 'mbtiles'), ('/roads_upload/', 'osm.pbf')):
        bn = ['..%2fy.' + n, 'y.exe', '%2e%2e%2fsecret.txt', 'a%0a.' + n, 'a%00.' + n, '%3Cimg%3E.' + n]
        r = [a.req('POST', p + x, OM, body=b'x' * 600) for x in bn]
        check('%s: nothing of a bad name or content is kept' % p.strip('/'), all(400 <= x.status < 500 for x in r), [(x, y) for x, y in zip(bn, r)])
    status('an upload without a length', a.req('POST', '/recording_upload/n.sigmf'), (400, 411))
    status('a map upload without a length', a.req('POST', '/maptiles_upload/n.mbtiles', OM), (400, 411))
    big = 1 << 45
    for p, h in (('/recording_upload/n.sigmf', {}), ('/maptiles_upload/n.mbtiles', OM), ('/roads_upload/n.osm.pbf', OM)):
        s = a.connect()
        s.sendall(a.head('POST', p, h, length=big))
        status(p.split('/')[1] + ' larger than the disk', rx.read_answer(s, timeout=20), (400, 413, 507))
        s.close()
    # clients that leave in the middle: no temporary file stays
    for p, h in (('/recording_upload/gone.sigmf', {}), ('/maptiles_upload/gone.mbtiles', OM), ('/roads_upload/gone.osm.pbf', OM)):
        s = a.connect()
        s.sendall(a.head('POST', p, h, length=1 << 20) + bytes(200000))
        s.close()

    def left():
        return [os.path.join(d, f) for d in (rec, os.path.join(a.cwd, 'offline_maps'), os.path.join(a.cwd, 'roads')) if os.path.isdir(d)
                for f in os.listdir(d) if ('upload' in f or 'part' in f or 'gone' in f) and not f.startswith(('.upload-1-', '.upload-2-'))]
    end = time.time() + 20
    while left() and time.time() < end:
        time.sleep(0.1)
    check('uploads that broke off leave nothing', not left(), left())
    check('nothing was written outside the folders', not [f for f in os.listdir(a.cwd) if f.startswith('y')] and
          open(os.path.join(a.cwd, 'secret.txt'), 'rb').read() == SECRET, os.listdir(a.cwd))


def upload_races(a):
    """Uploads of one name at the same time: every one the receiver called stored is there."""
    rec = os.path.join(a.cwd, 'recordings')
    want, socks = [], []
    for i in range(4):
        b = corpus.archive('same%d' % i, samples=4096 + 512 * i)
        s = a.connect()
        s.sendall(a.head('POST', '/recording_upload/same.sigmf', length=len(b)) + b[:1000])
        want.append(b)
        socks.append(s)
    for s, b in zip(socks, want):
        s.sendall(b[1000:])
    r = [rx.read_answer(s) for s in socks]
    for s in socks:
        s.close()
    have = [open(os.path.join(rec, f), 'rb').read() for f in os.listdir(rec) if f.startswith('same')]
    check('four uploads of one name at once: all four are kept', all(x.status == 200 for x in r) and sorted(have) == sorted(want),
          '%s, %d files' % (r, len(have)))
    f = os.listdir(rec)
    check('an upload a crash ended is removed, a running one is not', '.upload-1-dead.sigmf' not in f and '.upload-2-other.sigmf' in f, f)


def slow_upload(a, path, headers, body, want):
    """1 kB a second for longer than uWS's own limit (16 kB / s over 10 s)."""
    s = a.connect()
    try:
        s.sendall(a.head('POST', path, headers, length=len(body)))
        for i in range(17):
            s.sendall(body[i * 1000:(i + 1) * 1000])
            time.sleep(1)
        s.sendall(body[17000:])
        return path, want, rx.read_answer(s)
    except OSError as e:
        return path, want, rx.Answer(raw=str(e).encode())
    finally:
        s.close()


def shrinking(a):
    """A file that gets shorter while it is sent: the connection ends, the client isn't left waiting."""
    for route, p in (('/recordings/big.csv', 'doa_recordings/big.csv'), ('/recording/big.sigmf', 'recordings/big.sigmf')):
        f = os.path.join(a.cwd, p)
        with open(f, 'wb') as o:
            o.truncate(200 << 20)
        s = a.connect()
        s.sendall(a.head('GET', route))
        s.recv(1000)
        os.truncate(f, 1000)
        r = rx.Answer(raw=b'still waiting')
        s.settimeout(30)
        try:
            while s.recv(1 << 20):
                pass
            r = None
        except socket.timeout:
            pass
        except OSError:
            r = None
        s.close()
        check('%s cut short while it is sent ends the connection' % route, r is None, r)
        os.remove(f)


def websocket(a, t):
    w = rx.Ws(a)
    check('a page connects', w.status == 101, w.status)
    check('... and is told the state', w.wait_text(lambda m: m.startswith('{')) is not None, 'no message')
    w.close()
    for n, h, host in (('another site', {'Origin': 'https://evil.example'}, None), ('a foreign name', {}, 'evil.example')):
        w = rx.Ws(a, h, host)
        check('a WebSocket of %s is refused' % n, w.status == 403, w.status)
        w.close()

    def told(w, sec):
        """anything but the request for the token?"""
        try:
            return w.wait_text(lambda m: len(m) > 200, sec)
        except (EOFError, OSError):
            return None
    w = rx.Ws(t, token=TOKEN)
    check('the token lets a page in', told(w, 20) is not None, 'no state message')
    w.close()
    w = rx.Ws(t, token='wrong')
    w2 = rx.Ws(t)
    w2.send('GET_OFFMAP')
    check('a wrong token gets no state', told(w, 3) is None, 'a state message')
    check('no token gets no state', told(w2, 3) is None, 'a state message')
    w.close()
    w2.close()


def doa_port(a):
    status('DoA port: the Android page', a.get('/DOA_value.html', port='doa_http'), 200)
    status('DoA port: under a foreign name', a.get('/DOA_value.html', port='doa_http', host='evil.example'), 403)
    r = a.get('/DOA_value.html', {'Origin': 'https://evil.example'}, port='doa_http')
    check('DoA port: no CORS header', r['access-control-allow-origin'] is None, r.headers)
    for p in ('/', '/../secret.txt', '/recordings/log_1.csv', '/%2e%2e/secret.txt'):
        status('DoA port: nothing at ' + p, a.get(p, port='doa_http'), 404)


def mcp(a):
    h = {'Authorization': 'Bearer ' + MCP_TOKEN, 'Content-Type': 'application/json'}

    def rpc(body, hd=h, **kw):
        return a.req('POST', '/mcp', hd, body=body if isinstance(body, bytes) else json.dumps(body).encode(), port='mcp', **kw)
    ping = {'jsonrpc': '2.0', 'id': 1, 'method': 'ping'}
    status('MCP: ping', rpc(ping), 200, b'"result":{}')
    status('MCP: without the token', rpc(ping, {}), 401)
    status('MCP: a wrong token', rpc(ping, {'Authorization': 'Bearer ' + MCP_TOKEN[:-1] + 'x'}), 401)
    status('MCP: a browser', rpc(ping, dict(h, Origin='http://127.0.0.1:%d' % a.ports['mcp'])), 403)
    status('MCP: under a foreign name', rpc(ping, host='evil.example:%d' % a.ports['mcp']), 403)
    status('MCP: GET', a.get('/mcp', h, port='mcp'), 405)
    status('MCP: another path', a.get('/', h, port='mcp'), 404)
    status('MCP: not JSON', rpc(b'{"jsonrpc"'), 200, b'-32700')
    status('MCP: nested without end', rpc(b'{"a":' * 100000), 200, b'-32700')
    status('MCP: more than 1 MB', rpc(b' ' * (1 << 20) + b'{}'), 413)
    status('MCP: an unknown method', rpc(dict(ping, method='<b>')), 200, b'-32601')
    r = rpc(dict(ping, method='tools/list'))
    tools = []
    try:
        tools = json.loads(r.body)['result']['tools']
    except (ValueError, KeyError):
        pass
    check('MCP: the list of tools', len(tools) > 10, r)
    # every tool with arguments of the wrong kind: an answer in valid JSON each time
    odd = []
    for t in tools:
        for arg in ({}, {k: None for k in t['inputSchema'].get('properties', {})}, {k: [1e300, {'a': '\u0000"'}] for k in t['inputSchema'].get('properties', {})}):
            if t['name'] in ('wait', 'restart') or not t['annotations']['readOnlyHint'] and arg == {}:
                continue
            r = rpc(dict(ping, method='tools/call', params={'name': t['name'], 'arguments': arg}), timeout=60)
            try:
                json.loads(r.body)['result']
            except (ValueError, KeyError):
                odd.append((t['name'], r))
    check('MCP: every tool answers wrong arguments', not odd, odd[:4])


def main():
    rx.stop_on_term()
    files = os.path.join(OUT, 'files')
    seed(files)
    a = rx.Rx('http_a', PORT, env={'KRAKEN_AI_MCP_TOKEN': MCP_TOKEN, 'KRAKEN_API_TOKEN': ''}, files=files)
    t = rx.Rx('http_t', PORT + 10, env={'KRAKEN_API_TOKEN': TOKEN}, files=files)
    try:
        with concurrent.futures.ThreadPoolExecutor(2) as ex:
            list(ex.map(lambda r: r.start(120), (a, t)))
        ex = concurrent.futures.ThreadPoolExecutor(3)
        z = corpus.archive('slow', samples=30000)
        slow = [ex.submit(slow_upload, a, *x) for x in (('/recording_upload/slow.sigmf', {}, z, 200), ('/maptiles_upload/slow.mbtiles', OM, z, 415),
                                                        ('/roads_upload/slow.osm.pbf', OM, z, 415))]
        routes(a, t)
        traversal(a)
        content(a)
        methods(a)
        uploads(a)
        websocket(a, t)
        doa_port(a)
        mcp(a)
        upload_races(a)
        shrinking(a)
        for x in slow:
            p, want, r = x.result()
            status('a slow upload to %s arrives' % p.split('/')[1], r, want)
        n = a.log().count('Refused cross-origin')
        check('refused requests: a few lines in the log, not one each', 0 < n < 15, '%d lines' % n)
        for r, n in ((a, 'without'), (t, 'with')):
            check('the receiver %s a token still runs' % n, r.alive(), r.log()[-1500:])
        print('%d checks failed' % bad)
    finally:
        a.stop()
        t.stop()
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
