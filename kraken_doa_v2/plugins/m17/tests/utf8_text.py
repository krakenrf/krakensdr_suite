#!/usr/bin/env python3
"""B4 of the 2026-12-04 review: META text and SMS are UTF-8 (the spec);
what the decoder shows for each kind of byte sequence (through decoder
--file; the page shows the same string). Each case: a stream whose META
text is the given bytes (v2 Text Data, space padded), or an SMS packet.

  utf8_text.py [--dec DECODER] [--out DIR]       exit 1 on a difference"""
import argparse
import os
import re
import subprocess
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scene as S  # noqa: E402

CASES = [
    # (what, bytes sent, shown)
    ('valid multi-byte', 'Grüße 73 € SP5 ☺'.encode(), 'Grüße 73 € SP5 ☺'),
    ('4-byte character', 'QSL 📻 73'.encode(), 'QSL 📻 73'),
    ('invalid bytes', b'AB\xff\xfeCD', 'ABCD'),
    ('overlong form', b'A\xc0\xafB\xe0\x80\xafC', 'ABC'),
    ('surrogate', b'A\xed\xa0\x80B', 'AB'),
    ('beyond U+10FFFF', b'A\xf4\x90\x80\x80B', 'AB'),
    ('cut character at the end', b'ABC \xe2\x82', 'ABC'),
    ('continuation byte alone', b'A\x80\xbfB', 'AB'),
    ('NUL ends the text', b'AB\x00CD', 'AB'),
    ('C0 controls (ESC, BEL, TAB, LF)', b'A\x1b[31mB\x07C\tD\nE', 'A[31mBCDE'),
    ('DEL and C1 controls', b'A\x7fB\xc2\x85C\xc2\x9bD', 'ABCD'),
    ('bidi override / isolate', 'abc‮def⁦ghi⁩'.encode(), 'abcdefghi'),
    ('zero-width space / joiner kept', 'a​b‍c'.encode(), 'a​b‍c'),
    ('right-to-left text kept', 'שלום 73'.encode(), 'שלום 73'),
]


def blocks(raw):
    n = max(1, min(4, (len(raw) + 12) // 13))
    raw = raw[:13 * n]
    out = []
    for i in range(n):
        body = raw[13 * i:13 * i + 13]
        out.append(bytes([(((1 << n) - 1) << 4) | (1 << i)]) + body + b' ' * (13 - len(body)))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dec', default=os.path.join(S.HERE, '..', 'build', 'decoder'))
    ap.add_argument('--out', default='/tmp/m17_utf8')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    enc = S.Enc()
    rng = np.random.default_rng(4)
    parts, pos, calls = [], int(0.2 * S.FS), []
    t = S.type_v2('voice', 'none', 'text')
    for k, (what, raw, shown) in enumerate(CASES):
        call = 'ZL%dUT%s' % (k % 10, 'ABCDEFGHIJKLMNOP'[k])
        bl = blocks(raw)
        syms = S.preamble() + enc.lsf(S.lsd30('M17-M17', call, t, bl[0]))
        for i in range(48):
            syms += enc.stream(S.lsd30('M17-M17', call, t, bl[(i // 6) % len(bl)]), i % 6, i | (0x8000 if i == 47 else 0), bytes(16))
        syms += enc.eot()
        y = S.fm(syms, 0.0, 0.5, 0.0)
        parts.append((pos, y))
        calls.append(call)
        pos += len(y) + int(0.3 * S.FS)
    x = S.mix(parts, pos, 40.0, 0.5, rng)
    p = os.path.join(a.out, 'utf8.cf32')
    x.tofile(p)
    r = S.run_decoder(S.os.path.abspath(a.dec), p)
    got = {}
    for l in r.stdout.splitlines():
        m = re.match(r'^\[\s*[\d.]+ s\] Text from (\S+): (.*)$', l)
        if m:
            got.setdefault(m.group(1), m.group(2))
    bad = 0
    for (what, raw, shown), call in zip(CASES, calls):
        g = got.get(call)
        ok = g == shown
        bad += not ok
        print('%-4s %-34s sent %-44s shown %r' % ('ok' if ok else 'FAIL', what, raw.hex(' ') if len(raw) < 15 else raw[:14].hex(' ') + ' ..',
                                                 g))
    # an SMS packet in UTF-8 (tools/m17_gen.py --mode packet)
    sms = 'Zażółć gęślą jaźń ⚡'
    q = os.path.join(a.out, 'sms.cf32')
    subprocess.run([sys.executable, os.path.join(S.HERE, '..', 'tools', 'm17_gen.py'), q, '--at', '0.2', '--src', 'SP5ABC', '--dst', 'SP5XYZ',
                    '--mode', 'packet', '--sms', sms], check=True, capture_output=True)
    r = S.run_decoder(S.os.path.abspath(a.dec), q)
    m = re.search(r'Packet SP5ABC → SP5XYZ: SMS "(.*)"', r.stdout)
    ok = bool(m) and m.group(1) == sms
    bad += not ok
    print('%-4s %-34s sent %-44s shown %r' % ('ok' if ok else 'FAIL', 'SMS packet', sms, m.group(1) if m else None))
    os.remove(p)
    os.remove(q)
    if os.path.exists(q[:-5] + '.json'):
        os.remove(q[:-5] + '.json')
    print('%d of %d cases differ' % (bad, len(CASES) + 1))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
