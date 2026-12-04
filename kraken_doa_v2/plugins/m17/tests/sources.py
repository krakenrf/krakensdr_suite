#!/usr/bin/env python3
"""C2 / C3 of the 2026-12-04 review: who a transmission's talker, map point
and table row are filed under. A source that is no callsign (broadcast,
zero) names no talker, gets no map point and no table row - its text and
position stay events; a position goes under the extended callsign data's
originator when that is a callsign, else under the source when that is
one; leading spaces are characters of an address (" ZL1AB" is another
station than "ZL1AB", shown "_ZL1AB").

  sources.py [--dec DECODER] [--out DIR]       exit 1 on a difference"""
import argparse
import os
import re
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scene as S  # noqa: E402

POS = '-36.85,174.76'
# (source, META kinds in round robin, originator of the extended callsign
#  data, expected talker id or None, expected map point id or None)
CASES = [
    (' ZL1AB', ['text'], '', '_ZL1AB', None),
    ('ZL1AB', ['text'], '', 'ZL1AB', None),
    ('BROADCAST', ['text', 'gnss'], '', None, None),
    ('', ['gnss'], '', None, None),
    ('ZL5SRC', ['gnss', 'ecd'], 'ZL9ORG', 'ZL5SRC', 'ZL9ORG'),
    ('BROADCAST', ['gnss', 'ecd'], 'ZL9OTH', None, 'ZL9OTH'),
    ('ZL6SRC', ['gnss', 'ecd'], 'BROADCAST', 'ZL6SRC', 'ZL6SRC'),
]


def meta14(kind, orig, k):
    if kind == 'text':
        return S.G.text_blocks('sources %d' % k, False)[0]
    if kind == 'gnss':
        return S.G.gnss_meta(POS, 1)
    return S.G.addr6(orig) + S.G.addr6('M17-M17') + bytes(2)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dec', default=os.path.join(S.HERE, '..', 'build', 'decoder'))
    ap.add_argument('--out', default='/tmp/m17_sources')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    enc = S.Enc()
    rng = np.random.default_rng(6)
    parts, pos = [], int(0.2 * S.FS)
    for k, (src, kinds, orig, _, _) in enumerate(CASES):
        lsds = [S.lsd30('M17-M17', src, S.type_v2('voice', 'none', kd), meta14(kd, orig, k)) for kd in kinds]
        syms = S.preamble() + enc.lsf(lsds[0])
        for i in range(36):
            syms += enc.stream(lsds[(i // 6) % len(lsds)], i % 6, i | (0x8000 if i == 35 else 0), bytes(16))
        syms += enc.eot()
        y = S.fm(syms, 0.0, 0.5, 0.0)
        parts.append((pos, y))
        pos += len(y) + int(0.3 * S.FS)
    x = S.mix(parts, pos, 30.0, 0.5, rng)
    p = os.path.join(a.out, 'sources.cf32')
    x.tofile(p)
    r = S.run_decoder(os.path.abspath(a.dec), p)
    os.remove(p)
    out = r.stdout.splitlines()
    talkers = [m.group(1) for m in (re.match(r'^\[\s*[\d.]+ s\] \(talker\) (\S+) → ', l) for l in out) if m]
    i = next((n for n, l in enumerate(out) if l.startswith('map: ')), len(out))
    points = [l.split()[0] for l in out[i + 1:] if l.startswith('  ')]
    calls = [l for l in out if re.search(r'\] Call: ', l)]
    want_t = [c[3] for c in CASES if c[3]]
    want_p = sorted({c[4] for c in CASES if c[4]})
    bad = []
    if talkers != want_t:
        bad.append('talkers %s, want %s' % (talkers, want_t))
    if sorted(set(points)) != want_p:
        bad.append('map points %s, want %s' % (sorted(set(points)), want_p))
    if len(calls) != len(CASES):
        bad.append('%d calls announced, want %d' % (len(calls), len(CASES)))
    print('talkers %s; map points %s; %d calls' % (talkers, sorted(set(points)), len(calls)))
    for b in bad:
        print('FAIL ' + b)
    print('%d failed' % len(bad))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
