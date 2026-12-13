#!/usr/bin/env python3
"""P3 of the 2026-12-04 review: META text is shown only from blocks all
received since the text last changed, each of them twice
(docs/dev/plugin-m17.md "META text").
A change is recognised when a block's count differs from the stored
blocks' or a block differs from the one stored in its place.

Random streams of v2 texts (1-4 blocks) and v3-draft texts (1-15 blocks):
the text changes at random superframes (often to one of the same block
count), the blocks go round robin from the change (or in random order),
random frames are lost (up to 3 in a row). Through the decoder; its
"Text from" events must equal, in order, those of a reference model of
the rule fed with the superframes the receiver can assemble (the LICH
chunks of the frames sent, the CRC). Also counted: shown texts that were
never sent - possible only when a change can't be recognised (the new
text's blocks arrive only in places where no block of the old one was
received since its own change, with the same block count) and each block
of the mixture is then received twice.

  text_rule.py [--dec DECODER] [--n 60] [--seed 1] [--out DIR]
Exit 1 when the decoder and the model differ, or when the decoder shows a
text that was never sent (on these settings the rule shows none: the
residual is measured at harsher ones, docs/dev/plugin-m17.md "META text")."""
import argparse
import concurrent.futures as cf
import os
import re
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scene as S  # noqa: E402

PRINT = ''.join(chr(c) for c in range(0x21, 0x7F))


def rand_text(rng, v3, n=None):
    nmax = 15 if v3 else 4
    if n is None:
        n = int(rng.integers(1, nmax + 1))
    ln = int(rng.integers(13 * (n - 1) + 1, 13 * n + 1))
    t = ''.join(PRINT[int(rng.integers(0, len(PRINT)))] if rng.random() > 0.15 else ' ' for _ in range(ln))
    t = t.strip(' ') or 'x'
    return t


def model(meta_seq, v3):
    """the rule, on the META blocks the receiver gets (in order)"""
    have, n_st, blocks, seen, done, out = 0, 0, {}, {}, None, []
    for m in meta_seq:
        ctrl = m[0]
        if ctrl == 0:
            continue
        if not v3:
            need, blk = ctrl >> 4, ctrl & 15
            if need not in (1, 3, 7, 15) or blk not in (1, 2, 4, 8) or not need & blk:
                continue
            n = bin(need).count('1')
            slot = {1: 0, 2: 1, 4: 2, 8: 3}[blk]
        else:
            n, idx = ctrl >> 4, ctrl & 15
            if n < 1 or idx < 1 or idx > n:
                continue
            slot = idx - 1
        body = bytes(m[1:14])
        if n != n_st or (have >> slot & 1 and blocks[slot] != body):
            have, n_st, seen = 0, n, {}
        blocks[slot] = body
        have |= 1 << slot
        seen[slot] = seen.get(slot, 0) + 1
        if have & ((1 << n) - 1) != (1 << n) - 1 or any(seen.get(i, 0) < 2 for i in range(n)):
            continue
        s = b''.join(blocks[i] for i in range(n))
        z = s.find(b'\0')
        if z >= 0:
            s = s[:z]
        s = s.rstrip(b' ').decode('latin-1')
        if not s or s == done:
            continue
        done = s
        out.append(s)
    return out


def scene(seed, enc):
    rng = np.random.default_rng(seed)
    v3 = seed % 2 == 1
    nsf = int(rng.integers(30, 61))
    call, dst = 'ZL%dTX' % (seed % 10), 'M17-M17'
    cur = rand_text(rng, v3)
    since = 0
    order_random = rng.random() < 0.3
    texts_sent = {cur}
    metas = []
    for sf in range(nsf):
        if sf > 0 and rng.random() < 0.2:
            n_old = len(S.G.text_blocks(cur, v3))
            cur = rand_text(rng, v3, n_old if rng.random() < 0.6 else None)
            texts_sent.add(cur)
            since = sf
        bl = S.G.text_blocks(cur, v3)
        k = int(rng.integers(0, len(bl))) if order_random else (sf - since) % len(bl)
        metas.append(bl[k])
    t = S.type_v3('voice', 'none', 'text') if v3 else S.type_v2('voice', 'none', 'text')
    lsds = [S.lsd30(dst, call, t, m) for m in metas]
    syms = S.preamble() + enc.lsf(lsds[0])
    nfr = nsf * 6
    lost, run = set(), 0
    for i in range(nfr):
        if rng.random() < 0.1 and run < 3 and 0 < i < nfr - 1:
            lost.add(i)
            run += 1
        else:
            run = 0
    for i in range(nfr):
        fn = i | (0x8000 if i == nfr - 1 else 0)
        f = enc.stream(lsds[i // 6], i % 6, fn, bytes(rng.integers(0, 256, 16, dtype=np.uint8)))
        syms += [0] * len(f) if i in lost else f
    syms += enc.eot()
    y = S.fm(syms, float(rng.uniform(-1000, 1000)), 0.5, 0.0)
    x = S.mix([(int(0.2 * S.FS), y)], int(0.2 * S.FS) + len(y) + int(0.3 * S.FS), 40.0, 0.5, rng)
    # what the receiver assembles: the LSF's META, then every superframe of
    # six chunks (the latest of each counter) that passes the CRC
    seq = [lsds[0][14:28]]
    chunk, mask = {}, 0
    for i in range(nfr):
        if i in lost:
            continue
        c = i % 6
        chunk[c] = lsds[i // 6][5 * c:5 * c + 5]
        mask |= 1 << c
        if mask == 0x3F:
            l = b''.join(chunk[j] for j in range(6))
            if S.G.crc16(l) == 0:
                mask = 0
                seq.append(l[14:28])
    return x, model(seq, v3), texts_sent, v3, call


TEXT_EV = re.compile(r'^\[\s*[\d.]+ s\] Text from (\S+): (.*)$')


def run(seed, dec, enc, out):
    x, want, sent, v3, call = scene(seed, enc)
    p = os.path.join(out, 'text_%d.cf32' % seed)
    x.tofile(p)
    r = S.run_decoder(dec, p)
    got = [m.group(2) for m in (TEXT_EV.match(l) for l in r.stdout.splitlines()) if m and m.group(1) == call]
    ok = got == want
    if ok:
        os.remove(p)
    not_sent = [g for g in got if g not in sent]
    return dict(seed=seed, v3=v3, ok=ok, got=got, want=want, shown=len(got), not_sent=len(not_sent), changes=len(sent) - 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dec', default=os.path.join(S.HERE, '..', 'build', 'decoder'))
    ap.add_argument('--n', type=int, default=60)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--out', default='/tmp/m17_text')
    ap.add_argument('--enc2', default='')
    ap.add_argument('--quiet', action='store_true')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    e1 = S.Enc()
    e2 = S.Enc(a.enc2) if a.enc2 else e1
    with cf.ThreadPoolExecutor(3) as ex:
        res = list(ex.map(lambda s: run(s, a.dec, e2 if (s // 2) % 2 else e1, a.out), range(a.seed, a.seed + a.n)))
    bad = [r for r in res if not r['ok']]
    for r in bad[:5]:
        print('FAIL seed %d (%s): decoder %r, model %r' % (r['seed'], 'v3' if r['v3'] else 'v2', r['got'], r['want']))
    for v in (False, True):
        rs = [r for r in res if r['v3'] == v]
        print('%s: %d streams, %d text changes, %d texts shown, %d of them never sent (an unrecognisable change)' % (
            'v3 draft (1-15 blocks)' if v else 'v2 (1-4 blocks)', len(rs), sum(r['changes'] for r in rs), sum(r['shown'] for r in rs),
            sum(r['not_sent'] for r in rs)))
    print('%d of %d streams: the decoder differs from the rule' % (len(bad), len(res)))
    ns = sum(r['not_sent'] for r in res)
    if ns:
        print('FAIL %d texts shown that were never sent' % ns)
    sys.exit(1 if bad or ns else 0)


if __name__ == '__main__':
    main()
