#!/usr/bin/env python3
"""Y1 of the 2026-12-04 review: what the continuity rule costs ordinary
clear calls. Per Eb/N0 point 10 calls of 200 stream frames (2000 frames;
preamble + LSF, end of stream, EoT; carrier offsets within +-1.5 kHz; META
none / text / GNSS / round robin), 0.5 s apart. Every frame sent is one of:

  played       voice under its own callsign
  not decoded  no frame decoded at its place
  bad frame    decoded, but continued neither the stream nor a candidate
               (a wrong frame number / counter): held as a candidate and
               dropped when the next frame continued the stream
  suspect      held in SUSPECT after a LICH chunk contradicted the link setup
  unnamed      decoded before the call's link setup was known (its LSF
               lost, or after a call split: until it is named again)

and per point: SUSPECT entries per 1000 frames decoded, calls split.
Floor: no SUSPECT and no split at 15 dB; the --max-split limits (default
none at 8 dB and above) and the --max-suspect limits (frames held in
SUSPECT, % of those decoded: default 1 % at 8 dB, 3 % at 7 dB, 5 % at 6 dB)
fail the run. At 8 dB SUSPECT is a RATE (a Golay word decoded to a wrong
one; the second review measured 2.4 frames in 1000 over 60 s calls), so
that point runs 60 calls (12000 frames, --calls): enough to see a rate of
a few per 1000, not to tell 2 from 3; 10 calls (2000 frames) at the others,
where the table shows what is lost and why, not a precise rate.
"false EOS": a frame in the middle of a call whose end-of-stream bit was
decoded wrong (a stream frame carries no CRC; the convolutional code is
its only protection): the call ends there and its next frames go the
late-join way (named after 6) - a second span. Counted, and not held
against the split limit (the decoder can't tell it from a real end).

  clear_calls.py [--dec DECODER] [--db 6,7,8,10,15] [--seed 1] [--out DIR]"""
import argparse
import concurrent.futures as cf
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scene as S  # noqa: E402

TOL = 12
CALLS, FRAMES = 10, 200


def make(db, seed, ncalls):
    rng = np.random.default_rng(seed)
    used = set()
    parts, calls = [], []
    pos = int(0.2 * S.FS)
    enc = S.Enc()
    for c in range(ncalls):
        call, dst = S.callsign(rng, used), S.callsign(rng, used)
        meta = ['none', 'text', 'gnss', 'rr'][c % 4]
        text = 'call %d at %g dB' % (c, db)
        gps = '%.4f,%.4f' % (rng.uniform(-80, 80), rng.uniform(-179, 179))

        def tm(sf):
            k = meta if meta != 'rr' else ('text' if sf % 2 == 0 else 'gnss')
            t = S.type_v2('voice', 'none', k if k != 'none' else 'none')
            m = S.G.text_blocks(text, False)[sf % len(S.G.text_blocks(text, False))] if k == 'text' else \
                S.G.gnss_meta(gps, 1) if k == 'gnss' else bytes(14)
            return S.lsd30(dst, call, t, m)
        syms = S.preamble() + enc.lsf(tm(0))
        fr = []
        for i in range(FRAMES):
            fn = i | (0x8000 if i == FRAMES - 1 else 0)
            fr.append(len(syms))
            syms += enc.stream(tm(i // 6), i % 6, fn, bytes(rng.integers(0, 256, 16, dtype=np.uint8)))
        syms += enc.eot()
        y = S.fm(syms, float(rng.uniform(-1500, 1500)), 0.5, float(rng.uniform(0, 6.28)))
        parts.append((pos, y))
        calls.append(dict(call=call, frames=[pos + s * S.SPS - 5 for s in fr], lo=pos, hi=pos + len(y)))
        pos += len(y) + int(0.5 * S.FS)
    x = S.mix(parts, pos + int(0.3 * S.FS), db, 0.5, rng)
    return x, calls


def run(dec, db, seed, out, ncalls):
    x, calls = make(db, seed, ncalls)
    p = os.path.join(out, 'clear_%g.cf32' % db)
    x.tofile(p)
    r = S.run_decoder(dec, p)
    os.remove(p)
    frames, spans, marks = S.parse_dump(r.stderr)
    last = {}
    for f in frames:   # the last line of a position (a candidate taken after all is printed again)
        last[f[0]] = f
    pos = sorted(last)
    cnt = dict(played=0, not_decoded=0, bad_frame=0, suspect=0, unnamed=0, other=0)
    split_calls = false_eos = 0
    sus = sum(1 for m, a in marks if m == 'M17-SUSPECT')
    decoded = 0
    for c in calls:
        own = [sp for sp in spans if sp['id'] == c['call']]
        if len(own) > 1 or any(c['lo'] <= a <= c['hi'] for m, a in marks if m in ('M17-BREAK', 'M17-CONFIRM')):
            split_calls += 1
        for j, fa in enumerate(c['frames']):
            i = np.searchsorted(pos, fa - TOL)
            f = last[pos[i]] if i < len(pos) and abs(pos[i] - fa) <= TOL else None
            if f is None:
                cnt['not_decoded'] += 1
                continue
            decoded += 1
            if f[1] & 0x8000 and j < len(c['frames']) - 1:
                false_eos += 1   # its end-of-stream bit decoded wrong (no CRC on a stream frame)
            disp, src = f[4], f[5]
            if disp == 'voice' and src == c['call']:
                cnt['played'] += 1
            elif disp == 'cand':
                cnt['bad_frame'] += 1
            elif disp == 'suspect':
                cnt['suspect'] += 1
            elif disp == 'late':
                cnt['unnamed'] += 1
            else:
                cnt['other'] += 1
    return dict(db=db, n=ncalls * FRAMES, calls=ncalls, decoded=decoded, sus_per_1000=1000.0 * sus / max(1, decoded), sus=sus, split_calls=split_calls,
                false_eos=false_eos, **cnt)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dec', default=os.path.join(S.HERE, '..', 'build', 'decoder'))
    ap.add_argument('--db', default='6,7,8,10,15')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--out', default='/tmp/m17_clear')
    ap.add_argument('--max-split', default='8:0,10:0,15:0',
                    help='dB:calls split allowed at that point (not counting those by an end-of-stream bit decoded wrong)')
    ap.add_argument('--max-suspect', default='6:5,7:3,8:1', help='dB:%% of the frames decoded held in SUSPECT')
    ap.add_argument('--calls', default='8:60', help='dB:calls of 200 frames at that point (default 10)')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    dbs = [float(v) for v in a.db.split(',')]
    with cf.ThreadPoolExecutor(3) as ex:
        ncalls = {float(k): int(v) for k, v in (x.split(':') for x in a.calls.split(',') if x)}
        res = list(ex.map(lambda d: run(a.dec, d, a.seed + int(d * 10), a.out, ncalls.get(d, CALLS)), dbs))
    lim = {float(k): int(v) for k, v in (x.split(':') for x in a.max_split.split(',') if x)}
    slim = {float(k): float(v) for k, v in (x.split(':') for x in a.max_suspect.split(',') if x)}
    bad = []
    print('Eb/N0  frames decoded  played  not-decoded  bad-frame  suspect  unnamed  other   SUSPECT/1000  calls split  false EOS')
    for r in res:
        print('%5.1f  %6d %7d  %6d  %11d  %9d  %7d  %7d  %5d   %12.2f  %6d / %-3d  %5d' % (
            r['db'], r['n'], r['decoded'], r['played'], r['not_decoded'], r['bad_frame'], r['suspect'], r['unnamed'], r['other'],
            r['sus_per_1000'], r['split_calls'], r['calls'], r['false_eos']))
        if r['db'] >= 15 and (r['sus'] or r['split_calls']):
            bad.append('%g dB: SUSPECT %d, calls split %d (floor: none)' % (r['db'], r['sus'], r['split_calls']))
        if r['db'] in slim and 100.0 * r['suspect'] / max(1, r['decoded']) > slim[r['db']]:
            bad.append('%g dB: %.1f %% of the frames decoded held in SUSPECT (at most %g %%)' % (
                r['db'], 100.0 * r['suspect'] / max(1, r['decoded']), slim[r['db']]))
        if r['db'] in lim and r['split_calls'] - r['false_eos'] > lim[r['db']]:
            bad.append('%g dB: %d calls split (at most %d)' % (r['db'], r['split_calls'], lim[r['db']]))
    for b in bad:
        print('FAIL ' + b)
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
