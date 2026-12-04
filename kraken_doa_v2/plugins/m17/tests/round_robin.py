#!/usr/bin/env python3
"""Y3 of the 2026-12-04 review: META in round robin (the spec: "transmitted
in a simple round robin manner") is one call. Random streams whose
superframes alternate Text Data and GNSS (v2: TYPE's META type bits change
with them; v3 draft: its META kind), the position moving at random
superframes, sometimes extended callsign data as a third kind. Each must
give one talker span, the text reported once (when the text rule has its
blocks: tests/text_rule.py), and every position once per change (as
received: superframes are lost at random; once more when the extended
callsign data's originator arrives after a position, which moves to it).

  round_robin.py [--dec DECODER] [--n 40] [--seed 1] [--out DIR]   exit 1 on a failure"""
import argparse
import concurrent.futures as cf
import os
import re
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scene as S  # noqa: E402
import text_rule  # noqa: E402


def one(seed, dec, out):
    rng = np.random.default_rng(seed)
    v3 = seed % 3 == 0
    call, dst = 'ZL%dRR' % (seed % 10), 'M17-M17 C'
    text = 'round robin %d' % seed
    kinds = ['text', 'gnss'] + (['ecd'] if not v3 and rng.random() < 0.4 else [])
    nsf = int(rng.integers(12, 30))
    pos = [float(rng.uniform(-60, 60)), float(rng.uniform(-170, 170))]
    lsds, positions = [], []
    for sf in range(nsf):
        k = kinds[sf % len(kinds)]
        if k == 'gnss' and rng.random() < 0.3:
            pos = [pos[0] + 0.01, pos[1] - 0.01]
        if k == 'text':
            bl = S.G.text_blocks(text, v3)
            m = bl[(sf // len(kinds)) % len(bl)]
        elif k == 'gnss':
            m = S.G.gnss_meta('%.5f,%.5f' % tuple(pos), 1)
        else:
            m = S.G.addr6('ZL%dORIG' % (seed % 10)) + S.G.addr6('M17-M17') + bytes(2)
        t = S.type_v3('voice', 'none', k) if v3 else S.type_v2('voice', 'none', k)
        lsds.append(S.lsd30(dst, call, t, m))
    enc = S.Enc()
    syms = S.preamble() + enc.lsf(lsds[0])
    nfr = nsf * 6
    lost = {i for i in range(1, nfr - 1) if rng.random() < 0.04}
    for i in range(nfr):
        f = enc.stream(lsds[i // 6], i % 6, i | (0x8000 if i == nfr - 1 else 0), bytes(16))
        syms += [0] * len(f) if i in lost else f
    syms += enc.eot()
    y = S.fm(syms, float(rng.uniform(-1500, 1500)), 0.5, 0.0)
    x = S.mix([(int(0.2 * S.FS), y)], int(0.2 * S.FS) + len(y) + int(0.3 * S.FS), 30.0, 0.5, rng)
    # what the receiver gets: the LSF, then the superframes whose six chunks pass the CRC
    seq = [lsds[0]]
    chunk, mask = {}, 0
    for i in range(nfr):
        if i in lost:
            continue
        chunk[i % 6] = lsds[i // 6][5 * (i % 6):5 * (i % 6) + 5]
        mask |= 1 << (i % 6)
        if mask == 0x3F:
            l = b''.join(chunk[j] for j in range(6))
            if S.G.crc16(l) == 0:
                mask = 0
                seq.append(l)
    want_pos, last, tmeta = [], None, []
    for l in seq:
        t = (l[12] << 8) | l[13]
        if (((t >> 4) & 15) == 3) if v3 else (((t >> 5) & 3) == 0):
            tmeta.append(l[14:28])
    want_text = text_rule.model(tmeta, v3)
    orig = None
    for l in seq:
        t = (l[12] << 8) | l[13]
        gn = ((t >> 4) & 15) == 1 if v3 else ((t >> 5) & 3) == 1
        ec = ((t >> 4) & 15) == 2 if v3 else ((t >> 5) & 3) == 2
        if gn and l[14:28] != last:
            last = l[14:28]
            want_pos.append(last)
        # the extended callsign data's originator, once known, takes over a
        # position received before (it is reported again under that id)
        if ec and l[14:20] != orig:
            orig = l[14:20]
            if last is not None:
                want_pos.append(last)
    p = os.path.join(out, 'rr_%d.cf32' % seed)
    x.tofile(p)
    r = S.run_decoder(dec, p)
    os.remove(p)
    frames, spans, marks = S.parse_dump(r.stderr)
    texts = [l for l in r.stdout.splitlines() if re.search(r'\] Text from ', l)]
    posev = [l for l in r.stdout.splitlines() if re.search(r'\] Position from ', l)]
    fails = []
    if len(spans) != 1:
        fails.append('%d talker spans' % len(spans))
    if len(texts) != len(want_text) or len(want_text) > 1:
        fails.append('text reported %d times (the rule: %d)' % (len(texts), len(want_text)))
    if len(posev) != len(want_pos):
        fails.append('%d position reports, %d changes received' % (len(posev), len(want_pos)))
    return dict(seed=seed, v3=v3, fails=fails, kinds=len(kinds), pos=len(posev), text=len(texts))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dec', default=os.path.join(S.HERE, '..', 'build', 'decoder'))
    ap.add_argument('--n', type=int, default=40)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--out', default='/tmp/m17_rr')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    with cf.ThreadPoolExecutor(3) as ex:
        res = list(ex.map(lambda s: one(s, a.dec, a.out), range(a.seed, a.seed + a.n)))
    bad = [r for r in res if r['fails']]
    for r in bad[:8]:
        print('FAIL seed %d (%s): %s' % (r['seed'], 'v3' if r['v3'] else 'v2', '; '.join(r['fails'])))
    print('%d round-robin streams (%d with three META kinds), %d texts and %d position reports; %d failed' % (
        len(res), sum(1 for r in res if r['kinds'] == 3), sum(r['text'] for r in res), sum(r['pos'] for r in res), len(bad)))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
