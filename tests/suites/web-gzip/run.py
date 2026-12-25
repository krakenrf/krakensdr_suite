#!/usr/bin/env python3
"""The page is served as the file is at that moment: raw to who doesn't ask
for gzip, gzip'd (about a third) to who does, after an edit too."""
import gzip
import os
import shutil
import ssl
import sys
import time
import urllib.error
import urllib.request

ROOT, OUT = os.environ['KT_ROOT'], os.environ['KT_OUT']
sys.path.insert(0, os.path.join(ROOT, 'kraken_doa_v2/tools/pagetest'))
from stack import Stack  # noqa: E402

bad = 0


def check(name, ok, why=''):
    global bad
    print('PASS ' + name if ok else 'FAIL %s: %s' % (name, why), flush=True)
    bad += not ok


def get(path, **headers):
    r = urllib.request.Request(url + path, headers={k.replace('_', '-'): v for k, v in headers.items()})
    try:
        with urllib.request.urlopen(r, timeout=10, context=ssl._create_unverified_context()) as a:
            return a.status, a.headers, a.read()
    except urllib.error.HTTPError as e:
        return e.code, e.headers, e.read()


def gz_of(path, want, sec=20):
    """the gzip'd answer (made in the background: raw until it is ready), or None"""
    end = time.time() + sec
    while time.time() < end:
        _, h, b = get(path, Accept_Encoding='br, gzip, deflate')
        got = gzip.decompress(b) if h.get('Content-Encoding') == 'gzip' else b
        if got != want:
            return None, 'other bytes than the file'
        if h.get('Content-Encoding') == 'gzip':
            return b, ''
        time.sleep(0.1)
    return None, 'never gzip'


page = os.path.join(OUT, 'page.html')
shutil.copy(os.path.join(ROOT, 'kraken_doa_v2/kraken_doa.html'), page)
st = Stack(os.path.join(OUT, 'st'), exe=os.path.join(ROOT, 'kraken_doa_v2/kraken_doa'), page=page, heimdall=False).start()
try:
    url = st.url.rstrip('/')
    with open(page, 'rb') as f:
        body = f.read()
    _, h, b = get('/')
    check('no Accept-Encoding: the file as it is', b == body and not h.get('Content-Encoding'), '%d bytes, %s' % (len(b), h.get('Content-Encoding')))
    _, h, b = get('/', Accept_Encoding='gzip;q=0, identity')
    check('gzip;q=0: the file as it is', b == body and not h.get('Content-Encoding'), str(h.get('Content-Encoding')))
    b, why = gz_of('/', body)
    check('gzip: the same page in under 40 % of the bytes', b is not None and len(b) < 0.4 * len(body), why or len(b))
    _, h, _ = get('/', Accept_Encoding='gzip')
    check('the page is still never stored', 'no-store' in h.get('Cache-Control', ''), h.get('Cache-Control'))
    # an edit shows on the next load, whatever was gzip'd before
    body2 = body.replace(b'</title>', b' edited</title>', 1)
    with open(page + '.new', 'wb') as f:
        f.write(body2)
    os.replace(page + '.new', page)
    b, why = gz_of('/', body2)
    check('an edited page goes out at once, then gzip\'d', body2 != body and b is not None, why)
    lib = '/vendor/maplibre/maplibre-gl-csp.js'
    with open(os.path.join(ROOT, 'kraken_doa_v2/web_vendor/maplibre/maplibre-gl-csp.js'), 'rb') as f:
        want = f.read()
    b, why = gz_of(lib, want)
    check('a map library gzip\'d', b is not None and len(b) < 0.5 * len(want), why or len(b))
    _, h, _ = get(lib, Accept_Encoding='gzip')
    code, _, b = get(lib, If_None_Match=h.get('ETag') or 'none', Accept_Encoding='gzip')
    check('... and not sent again to a browser that has it', code == 304 and not b, 'status %d' % code)
finally:
    st.stop()
sys.exit(1 if bad else 0)
