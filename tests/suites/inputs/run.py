#!/usr/bin/env python3
"""Damaged and hostile input: the file and text parsers on their own (built
with the address and undefined-behaviour sanitizers, seeded mutations), then a
receiver and heimdall with the network and the plugins against them.

run.py [group or parser ...]    only these (default: all)"""
import concurrent.futures
import os
import platform
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', 'http'))
import corpus as c  # noqa: E402
import live  # noqa: E402

ROOT, OUT = os.environ['KT_ROOT'], os.environ['KT_OUT']
JOBS = int(os.environ.get('KT_JOBS', '4'))
PORT = int(os.environ.get('KT_PORT', '38500'))
K = os.path.join(ROOT, 'kraken_doa_v2')
FUZZ = os.path.join(HERE, 'fuzz')
SAN = ('-std=c++20 -O1 -g1 -fno-omit-frame-pointer -fsanitize=address,undefined,float-cast-overflow -fno-sanitize=vptr '
       '-fno-sanitize-recover=all -D_GLIBCXX_ASSERTIONS -Iinclude -Iplugins/sdk -Iexternal/pffft -Isrc/sigclass').split()
os.environ['TMPDIR'] = OUT   # (the compilers' temporary files)
bad = 0
mu = threading.Lock()


def check(name, ok, got=''):
    global bad
    with mu:
        print('PASS ' + name if ok else 'FAIL %s: %s' % (name, got), flush=True)
        bad += not ok
    return ok


SECTIONS = 264   # a road file's section table: 8 bytes, then (offset, bytes, count) of each


# --- the parsers -------------------------------------------------------------
# target: sources, libraries, mutations, longest input that is a crash report's size
TARGETS = {
    'sigmf': ('src/sigmf.cpp src/geo_address.cpp', '-lcrypto', 25000),
    'json': ('src/geo_address.cpp', '', 15000),
    'roadfile': ('src/roads_file.cpp src/roads_preamble.cpp', '-lz', 40000),
    'pbf': ('src/roads_import.cpp src/osm_pbf.cpp src/roads_file.cpp src/roads_preamble.cpp src/utils/platform.cpp src/utils/fs_compat.cpp',
            '-lz -lpthread', 2500),
    'archive': ('src/bearing_archive.cpp src/bearing_ids.cpp src/utils/fs_compat.cpp', '-lsqlite3 -lz', 40000),
    'gpsd': ('src/networking/gpsd_client.cpp', '-lpthread', 60000),
    'catalog': ('src/geo_address.cpp src/roads_store.cpp src/https_client.cpp src/utils/fs_compat.cpp src/utils/process_posix.cpp', '-lz -lssl -lcrypto -lpthread', 15000),
    'settings': ('src/settings_store.cpp src/geo_address.cpp src/utils/fs_compat.cpp', '-lpthread', 600),
    'model': ('src/sigclass/model.cpp src/sigclass/features.cpp', '-lz -lpthread', 60),
}


def cases():
    """The seeds of each target and, by name, every input that found a bug."""
    big = 1e300
    row = 'r/a.sigmf-'
    inf = c.meta(**{'core:num_channels': float('nan'), 'captures': [{'core:sample_start': float('nan')}]}).replace(b'NaN', b'1e999')
    tpv = b'{"class":"TPV","mode":3,"time":"2026-06-16T12:34:56.250Z","lat":-36.85,"lon":174.76,"altMSL":12.5,"speed":13.1,"track":271.5}\n'
    return {
        'sigmf': {
            'one stream': c.archive(), 'five channels': c.archive(channels=5, **{'krakensdr:format': 'full'}),
            'pax names': c.pax(path=row + 'meta', size=len(c.meta())) + c.member('x', c.meta()) + c.member(row + 'data', b'x' * 600) + c.END,
            'every field': c.meta(**{'krakensdr:band': {'offset_hz': 1, 'tuner_hz': 2, 'bandwidth_hz': 3}, 'krakensdr:track': [[1, 2, 3, 4]],
                                     'core:trailing_bytes': 16, 'core:geolocation': {'type': 'Point', 'coordinates': [1, 2, 3]},
                                     'spatial:element_geometry': [{'point': [0, 0, 0]}], 'krakensdr:station': {'lat': 1, 'lon': 2, 'heading': 3}}),
            # back to the pax header, for ever, the list growing (the size wraps the offset to 0)
            'a pax size near 2^64': c.pax(size=2 ** 64 - 1536) + c.member('a', b'x') + c.archive(),
            'a pax size near 2^64 of a folder': c.pax(size=2 ** 64 - 1536) + c.member('a', b'x', b'5') + c.archive(),
            'a base-256 size of 2^63': c.member('a', b'x', octal=b'\x80' + bytes(3) + b'\x7f' + b'\xff' * 7) + c.archive(),
            # read the same record for ever (a length that wraps back to it)
            'a pax record length near 2^64': c.member('PaxHeaders/x', b'9 a=bcde\n18446744073709551607 path=x\n', b'x') + c.archive(),
            'a datatype of 30 digits': c.meta(**{'core:datatype': 'ci' + '9' * 30 + '_le'}),
            'numbers no integer holds': c.meta(captures=[{'core:sample_start': big, 'core:global_index': big, 'krakensdr:phase_state': big, 'core:header_bytes': big}]),
            'a channel count of 1e300': c.meta(**{'core:num_channels': big}), 'a channel index of -1e300': c.meta(**{'spatial:channel_index': -big}),
            'negative trailing bytes': c.meta(**{'core:trailing_bytes': -5}), 'negative header bytes': c.meta(captures=[{'core:header_bytes': -7}]),
            'infinite numbers': inf,
        },
        'json': dict({'object %d' % i: b for i, b in enumerate(c.JSONS)},
                     **{'nested 100000 deep': b'[' * 100000, 'nested objects 100000 deep': b'{"a":' * 100000, 'a string without end': b'{"a":"' + b'x' * 1000 + b'\\'}),
        'pbf': {'an extract': c.pbf(), 'an extract, not compressed': c.pbf(False),
                'a field far longer than its block': c.pbf(False) + c.blob(b'OSMData', b'\x0a' + c.uv(1 << 40) + b'x' * 100, False),
                'a string far longer than its table': c.pbf(False) + c.blob(b'OSMData', c.ld(1, b'\x0a' + c.uv(1 << 62) + b'x' * 100) + b'\x12\0', False)},
        'roadfile': {},      # (made by the importer from the extract)
        'archive': {},       # (made by the program itself)
        'gpsd': {
            'a fix': b'{"class":"DEVICES","devices":[{"class":"DEVICE","path":"/dev/ttyACM0"}]}\n' + tpv +
                     b'{"class":"ATT","heading":123.4}\n{"class":"SKY","uSat":9,"nSat":14,"satellites":[{"PRN":1,"used":true},{"PRN":2,"used":false}]}\n',
            'numbers that are none': tpv + b'{"class":"TPV","mode":3,"lat":nan,"lon":1e999,"altMSL":-inf,"speed":inf,"track":nan}\n{"class":"ATT","heading":nan}\n',
            'a mode of 1e30': b'{"class":"TPV","mode":1e30}\n', 'a fraction of 1e300 seconds': b'{"class":"TPV","mode":2,"time":"2026-06-16T12:34:56.1e300Z"}\n',
            'satellite counts of 1e30': b'{"class":"SKY","uSat":1e30,"nSat":-1e30}\n',
            'a position off the Earth': tpv + b'{"class":"TPV","mode":3,"lat":500,"lon":-9000}\n',
        },
        'catalog': {
            'a list': c.CATALOG, 'an address on another server': c.CATALOG.replace(b'kt.test/nz', b'evil.example/nz'), 'coordinates past every number': c.CATALOG.replace(b'174.5', b'1e999'),
            'an id that climbs': c.CATALOG.replace(b'"nz"', b'"../../nz"'), 'nested without end': b'{"type":' + b'[' * 200000,
            'coordinates nested without end': c.CATALOG.replace(b'[[[[', b'[' * 100000), 'markup in the name': c.CATALOG.replace(b'New Zealand', b'<img src=x>\\u0000\\ud800'),
        },
        'settings': {
            'whole': b'{\n  "recorder_duration_s": 60,\n  "waterfall_speed": 7,\n  "recorder_dir": "x\\"y",\n  "station_color": "none"\n}\n',
            # (these were replaced by the defaults at once, no copy left)
            'cut short': b'{\n  "recorder_duration_s": 60,\n  "waterfall_speed": 7,\n  "station_callsi', 'only zeros': bytes(4096), 'empty': b'',
            # (this was used as it is and saved as 0)
            'text in the place of a number': b'{"recorder_duration_s": "abc", "waterfall_speed": null}', 'a list in the place of a number': b'{"waterfall_speed": [1,2]}',
            'a number no JSON holds': b'{"waterfall_speed": nan, "recorder_duration_s": 1e999}', 'nested': b'{"a":' * 5000 + b'"waterfall_speed": 3',
        },
        'model': {'the model as it is': b'x', 'zeros': bytes(41), 'cut short': b'\x01\x10\x27\0\0\0\0\0\0'},
    }


def no_aslr(cmd):
    """The sanitizers' shadow memory needs a fixed layout on newer kernels."""
    return (['setarch', platform.machine(), '-R'] if sys.platform == 'linux' else []) + cmd


def tail(b, n=1200):
    t = b.decode(errors='replace')
    t = t.split('Process memory map follows')[0]
    at = [t.find(k) for k in ('runtime error', 'AddressSanitizer', 'LeakSanitizer', 'Assertion') if k in t]
    return (t[max(0, min(at) - 200):min(at) + n] if at else t[-n:]).strip()


def build(cmd, cwd=K):
    r = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return None if r.returncode == 0 else tail(r.stdout)


def compile_target(name):
    src, libs, _ = TARGETS[name]
    exe = os.path.join(OUT, 'kt_fz_' + name)
    objs = []
    if name == 'model':
        for f in ('pffft.c', 'pffft_common.c'):
            o = os.path.join(OUT, f + '.o')
            e = build(['gcc', '-O1', '-w', '-c', 'external/pffft/' + f, '-o', o])
            if e:
                return e
            objs.append(o)
    # (catalog takes a whole .cpp in for one function of it: the linker drops the rest)
    more = '-DUWS_NO_ZLIB -Isrc -IuWebSockets/src -IuWebSockets/uSockets/src -ffunction-sections -fdata-sections -Wl,--gc-sections'.split() if name == 'catalog' else []
    return build(['g++'] + SAN + more + [os.path.join(FUZZ, name + '.cpp'), os.path.join(FUZZ, 'driver.cpp')] + src.split() + objs + ['-o', exe] + libs.split())


def run_target(name, files):
    d = os.path.join(OUT, name)
    env = dict(os.environ, KT_OUT=d, KT_MODEL=os.path.join(K, 'sigclass.model'), ASAN_OPTIONS='detect_leaks=1:allocator_may_return_null=1:hard_rss_limit_mb=3000')
    exe = os.path.join(OUT, 'kt_fz_' + name)
    if name == 'archive':
        subprocess.run(no_aslr([exe, '1', '0', d, os.devnull]), env=dict(env, KT_SEEDS=d + '/in'), stdout=subprocess.DEVNULL)
        files += [os.path.join(d, 'in', f) for f in sorted(os.listdir(d + '/in'))]

    def go(runs, fs, limit):
        try:
            r = subprocess.run(no_aslr([exe, '20261224', str(runs), d] + fs), env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=limit)
            return r.returncode == 0, 'exit code %d: %s' % (r.returncode, tail(r.stdout))
        except subprocess.TimeoutExpired:
            return False, 'still running after %d s' % limit
    good = []
    for f in files:
        if check('%s: %s' % (name, os.path.basename(f).replace('_', ' ')), *go(0, [f], 120)):
            good.append(f)
    n = TARGETS[name][2]
    if good:
        check('%s: %d mutations' % (name, n), *go(n, good, 900))


def parsers(only=None):
    cs = cases()
    paths = {}
    for t, m in cs.items():
        os.makedirs(os.path.join(OUT, t, 'in'))
        paths[t] = []
        for n, b in m.items():
            p = os.path.join(OUT, t, 'in', n.replace(' ', '_'))
            with open(p, 'wb') as f:
                f.write(b)
            paths[t].append(p)
    # the road file: what the importer makes of the extract
    order = [t for t in ('pbf', 'model', 'sigmf', 'archive', 'roadfile', 'json', 'gpsd', 'catalog', 'settings') if t in (only or TARGETS)]   # (the longest first)
    exe = os.path.join(OUT, 'kt_importer')
    if not os.path.exists(exe):
        os.symlink(os.path.join(K, 'kraken_doa'), exe)
    out = os.path.join(OUT, 'roadfile', 'in', 'a_road_file')
    r = subprocess.run([exe, '--roads-import', paths['pbf'][0], out, '--tmp', OUT], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if not check('the importer reads the extract (roads, a restriction)', r.returncode == 0 and b'"restrictions":1' in r.stdout, tail(r.stdout)):
        return
    paths['roadfile'].append(out)
    # (an empty section whose offset is far outside: added to the file's address)
    b = bytearray(open(out, 'rb').read())
    n = 0
    for at in range(SECTIONS, SECTIONS + 24 * struct.unpack_from('<I', b, 260)[0], 24):
        if struct.unpack_from('<Q', b, at + 8)[0] == 0:
            struct.pack_into('<Q', b, at, 0xfe << 56)
            n += 1
    assert n, 'no empty section in the road file'
    paths['roadfile'].append(out + '_with_an_empty_section_far_outside')
    with open(paths['roadfile'][-1], 'wb') as f:
        f.write(b)

    def one(t):
        e = compile_target(t)
        if e:
            check('%s builds' % t, False, e)
        else:
            run_target(t, paths[t])
    with concurrent.futures.ThreadPoolExecutor(JOBS) as ex:
        list(ex.map(one, order))


# --- HTTPS answers -----------------------------------------------------------
def https():
    """Answers of the map, address and submission servers (chunk lengths, endless and cut bodies)."""
    exe = os.path.join(OUT, 'kt_https')
    e = build(['g++'] + SAN + [os.path.join(FUZZ, 'https.cpp'), 'src/https_client.cpp', 'src/geo_http.cpp', 'src/utils/tls_compat.cpp',
                               'src/utils/fs_compat.cpp', 'src/utils/process_posix.cpp', '-o', exe,
                               '-lssl', '-lcrypto', '-lpthread', '-ldl'])
    if e:
        return check('https builds', False, e)
    cert, key = os.path.join(OUT, 'kt_ca.pem'), os.path.join(OUT, 'kt_srv.pem')
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', key, '-out', cert, '-days', '2', '-subj', '/CN=kt.test',
                    '-addext', 'subjectAltName=DNS:kt.test'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    ok = b'HTTP/1.1 200 OK\r\n'
    ch = ok + b'Transfer-Encoding: chunked\r\n\r\n'
    body = b'5\r\n[1,2]\r\n0\r\n\r\n'
    # path: (what is sent, whether `ok` is expected, the body's length then)
    A = {
        'plain': (ok + b'Content-Length: 5\r\n\r\n[1,2]', True, 5), 'chunked': (ch + body, True, 5),
        # the position went back to this same chunk (its length wraps), the body growing for ever
        'a chunk length near 2^64': (ch + b'64\r\n' + b'1' * 100 + b'\r\nffffffffffffffec\r\n' + b'x' * 5000, False, 0),
        'a chunk length of -6': (ch + b'64\r\n' + b'1' * 100 + b'\r\n-6\r\n' + b'x' * 5000, False, 0),
        'a chunk longer than the answer': (ch + b'7fffffff\r\n[1,2]\r\n0\r\n\r\n', False, 0), 'a chunk without a length': (ch + b'\r\n\r\n\r\n', None, 0),
        'no end of the chunks': (ch + b'5\r\n[1,2]\r\n', False, 0), 'nothing': (b'', False, 0), 'no HTTP': (b'\0' * 3000, False, 0),
        'a status of 2^40': (b'HTTP/1.1 1099511627776 OK\r\n\r\n', None, 0), 'a header without end': (ok + b'X: ' + b'a' * 3000000, False, 0),
        'an answer without end': (ok + b'\r\n' + b'a' * (80 << 20), False, 0), 'a bad length': (ok + b'Content-Length: -7\r\n\r\nx', None, 0),
        'a redirect': (b'HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1/\r\nContent-Length: 0\r\n\r\n', None, 0),
    }
    names = list(A)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('127.0.0.1', PORT + 90))
    srv.listen(20)

    def serve(s):
        try:
            s.settimeout(60)
            t = ctx.wrap_socket(s, server_side=True)
            q = b''
            while b'\r\n\r\n' not in q:
                d = t.recv(4096)
                if not d:
                    return
                q += d
            t.sendall(A[names[int(q.split()[1][1:])]][0])
            t.unwrap()
        except (OSError, ValueError):
            pass
        finally:
            s.close()

    def loop():
        while True:
            try:
                s, _ = srv.accept()
            except OSError:
                return
            threading.Thread(target=serve, args=(s,), daemon=True).start()
    threading.Thread(target=loop, daemon=True).start()
    env = dict(os.environ, SSL_CERT_FILE=cert, SSL_CERT_DIR=OUT, ASAN_OPTIONS='hard_rss_limit_mb=1500')

    def one(j):
        how, i = j
        _, want, n = A[names[i]]
        name = 'https %s: %s' % (how, names[i])
        try:
            r = subprocess.run(no_aslr([exe, str(PORT + 90), how, '/%d' % i]), env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=90)
        except subprocess.TimeoutExpired:
            return check(name, False, 'still running after 90 s')
        f = r.stdout.decode(errors='replace').split(' ', 3)
        check(name, r.returncode == 0 and len(f) == 4 and (want is None or f[0] == str(int(want))) and (not want or f[2] == str(n)),
              'exit code %d, %s %s' % (r.returncode, r.stdout[:200], tail(r.stderr)))
    with concurrent.futures.ThreadPoolExecutor(JOBS) as ex:
        list(ex.map(one, [(h, i) for h in ('request', 'geo', 'stream') for i in range(len(names))]))
    srv.close()


def main():
    alone = {'parsers': parsers}
    beside = {'https': https}       # (these mostly wait: side by side)
    for i, (n, f) in enumerate(live.GROUPS.items()):
        beside[n] = lambda f=f, i=i: f(PORT + 10 * i, check)

    def group(n):
        t0 = time.time()
        try:
            dict(alone, **beside)[n]()
        except Exception:
            check(n + ' runs through', False, traceback.format_exc()[-1500:])
        print('     %s: %.0f s' % (n, time.time() - t0), flush=True)
    live.rx.stop_on_term()
    args = sys.argv[1:]
    only = [a for a in args if a in TARGETS]
    if only:
        parsers(only)
    for n in alone:
        if n in args or not args:
            group(n)
    with concurrent.futures.ThreadPoolExecutor(len(beside)) as ex:
        list(ex.map(group, [n for n in beside if n in args or not args]))
    print('%d checks failed' % bad)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
