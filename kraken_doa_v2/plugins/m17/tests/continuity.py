#!/usr/bin/env python3
"""P2 of the 2026-12-04 review: talker identity and clear / encrypted are
facts about ONE continuous stream (docs/dev/plugin-m17.md "One continuous
stream"). Random scenes from the envelope, each checked frame by frame
against the harm bounds (zero failures allowed):

 H1  no frame of an encrypted transmission reaches the audio when the
     stream breaks between it and the one before (timing, frame number or
     LICH counter). A takeover that continues all three is indistinguishable
     on the air but by its LICH: its frames before the first decoded one
     whose identity chunk differs may be taken for the one before (5 when
     none is lost)
 H2  no frame is played as, or credited to, a callsign other than its own
     station's (the same allowance for an indistinguishable takeover)
 H3  every talker span lies inside its own station's transmission (from its
     first frame to the end of its last; the same allowance), and where
     stations overlap no span contains a slot in which another station's
     frame was decoded (credited to anyone or held as a candidate). The
     mirrored allowance (review 3): frames of an UNNAMED run of the station
     before - every decoded line of them a candidate or joined late,
     credited to no callsign - that the next station continues in all
     three may lie at the start of the next station's span (nothing on the
     air says whose they are; the run's tail only, back to its last frame
     credited to a name). Bound as the decoder stands: the run's frames
     after its last decoded identity chunk that differs from the
     successor's - at most 5 with nothing lost, up to 6 more per such chunk
     lost, the whole run if all are lost. Cost: bearing rows of one talker;
     never audio, never a named station's frame. Counted and printed. A
     frame credited to a named station inside another's span still fails,
     and so does an unnamed run the next station does not continue

Envelope: 2-4 stations in turn on one frequency (the first in 30 % of the
scenes an LSF followed by 0-5 of its frames only, so that the next may
land on the LSF's grid; stations with an LSF start at frame 0, counter 0 in
85 %, as the spec has it); clear, scrambler, AES or
v3-draft TYPE (clear / AES); voice 3200, 1600 + data, data; gap -0.5 .. 1.0 s
(negative = overlap, 15 % exactly 0); each station with or without
end-of-stream frame and EoT, with or without preamble + LSF, its first 0-12
frames missing; random LICH phase and FN start; levels within 10 dB,
carrier offsets within +-1.5 kHz, Eb/N0 8-20 dB; META none / text / GNSS /
round robin. A third of the changes of station are adversarial: the new
station continues some or all of (a) timing, (b) frame number, (c) counter
of the one before (and sometimes its callsigns, with another encryption).

Also the yield Y2: frames of a station joined without its LSF until it is
named - and a floor: a station of which a whole superframe (its frames with
counters 0-5) was decoded as sent must be named.

  continuity.py [--dec DECODER] [--n 300] [--seed 1] [--enc2 m17enc.py]
                [--out DIR] [--jobs 3]
Half the scenes use --enc2's frames when given (an independent encoder),
the rest tools/m17_gen.py's. Exit 1 on any harm-bound failure."""
import argparse
import concurrent.futures as cf
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scene as S  # noqa: E402

ENCS_V2 = ['none', 'none', 'none', 'scr8', 'scr16', 'scr24', 'aes128', 'aes192', 'aes256']
ENCS_V3 = ['none', 'none', 'aes128', 'aes256', 'scr16']
TOL = 12   # samples between a decoded frame and its truth


def station(rng, used, first):
    v3 = rng.random() < 0.2
    enc = (ENCS_V3 if v3 else ENCS_V2)[int(rng.integers(0, len(ENCS_V3 if v3 else ENCS_V2)))]
    mode = ['voice', 'voice', 'voice1600', 'data'][int(rng.integers(0, 4))]
    if v3 and mode == 'voice1600':
        mode = 'voice'
    meta = ['none', 'text', 'gnss', 'rr'][int(rng.integers(0, 4))] if enc == 'none' else ('iv' if enc.startswith('aes') else 'none')
    st = dict(call=S.callsign(rng, used), dst=S.callsign(rng, used), v3=v3, enc=enc, mode=mode, meta=meta,
              n=int(rng.integers(20, 61)), lich0=int(rng.integers(0, 6)), fn0=int(rng.integers(0, 32768)),
              lsf=first and rng.random() < 0.8 or (not first and rng.random() < 0.5), miss=0 if first else int(rng.integers(0, 13)),
              eos=rng.random() < 0.5, eot=rng.random() < 0.5, level=float(rng.uniform(-10, 0)),
              offset=float(rng.uniform(-1500, 1500)), phase=float(rng.uniform(0, 6.283)),
              text=''.join(chr(int(rng.integers(0x21, 0x7F))) for _ in range(int(rng.integers(1, 40)))),
              gps='%.4f,%.4f' % (rng.uniform(-80, 80), rng.uniform(-179, 179)), adv=None)
    if st['lsf']:
        st['miss'] = 0
        # the spec: a stream's first frame has number 0 and LICH counter 0
        # (a few transmitters that start elsewhere: the candidate way)
        if rng.random() < 0.85:
            st['fn0'] = st['lich0'] = 0
    if first and rng.random() < 0.3:
        # the LSF and then none or few of its frames decoded (review 2, F1):
        # the next station may land on the LSF's grid
        st['lsf'] = True
        st['n'] = int(rng.integers(0, 6))
        st['eos'] = st['eot'] = False
    st['iv'] = bytes(rng.integers(0, 256, 14, dtype=np.uint8))
    return st


def sf_type_meta(st, sf):
    """TYPE and META of superframe sf"""
    kind = st['meta']
    if kind == 'rr':
        kind = 'text' if sf % 2 == 0 else 'gnss'
    if st['v3']:
        mk = {'none': 'none', 'text': 'text', 'gnss': 'gnss', 'iv': 'iv'}[kind]
        t = S.type_v3(st['mode'], st['enc'], mk if st['enc'] == 'none' or mk == 'iv' else 'none')
    else:
        t = S.type_v2(st['mode'], st['enc'], kind if kind in ('text', 'gnss') else 'none')
    if kind == 'text':
        bl = S.G.text_blocks(st['text'], st['v3'])
        m = bl[sf % len(bl)]
    elif kind == 'gnss':
        m = S.G.gnss_meta(st['gps'], 1)
    elif kind == 'iv':
        m = st['iv']
    else:
        m = bytes(14)
    return t, m


def symbols(st, enc, rng):
    """the station's symbols and its frames' truth: (symbol index of the frame, kind, fn, cnt)"""
    syms, truth = [], []
    if st['lsf']:
        syms += S.preamble()
        t, m = sf_type_meta(st, st['lich0'] // 6)
        truth.append((len(syms), 'lsf', -1, -1))
        syms += enc.lsf(S.lsd30(st['dst'], st['call'], t, m))
    for i in range(st['n']):
        if i < st['miss']:
            continue
        cnt = (st['lich0'] + i) % 6
        t, m = sf_type_meta(st, (st['lich0'] + i) // 6)
        fn = (st['fn0'] + i) & 0x7FFF
        if st['eos'] and i == st['n'] - 1:
            fn |= 0x8000
        truth.append((len(syms), 'stream', fn, cnt))
        syms += enc.stream(S.lsd30(st['dst'], st['call'], t, m), cnt, fn, bytes(rng.integers(0, 256, 16, dtype=np.uint8)))
    if st['eot']:
        syms += enc.eot()
    return syms, truth


def make_scene(seed, enc):
    rng = np.random.default_rng(seed)
    used = set()
    ns = int(rng.integers(2, 5))
    sts = [station(rng, used, True)]
    for s in range(1, ns):
        b = station(rng, used, False)
        a = sts[-1]
        if rng.random() < 0.35:
            # adversarial: b continues some of a's timing / FN / counter
            a['eos'] = a['eot'] = False
            b['lsf'] = False
            full = rng.random() < 0.4
            cond = {'a': True, 'b': True, 'c': True} if full else {k: rng.random() < 0.5 for k in 'abc'}
            if not full and all(cond.values()):
                cond[['a', 'b', 'c'][int(rng.integers(0, 3))]] = False
            if rng.random() < 0.3:
                b['call'], b['dst'] = a['call'], a['dst']
                b['v3'] = a['v3']
                b['enc'] = 'aes128' if a['enc'] == 'none' else 'none'
                if b['v3'] and b['mode'] == 'voice1600':
                    b['mode'] = 'voice'
                b['meta'] = 'iv' if b['enc'] != 'none' else 'none'
            b['adv'] = cond
        sts.append(b)
    for st in sts:
        st['amp'] = 0.5 * 10 ** (st['level'] / 20)
    spread = max(st['level'] for st in sts) - min(st['level'] for st in sts)
    ebn0_top = float(rng.uniform(8 + spread, 20)) if spread < 12 else 20.0
    # place them: station s+1 after s's last symbol + the gap
    parts, frames, pos = [], [], int(0.2 * S.FS)
    prev_end = None
    for si, st in enumerate(sts):
        syms, truth = symbols(st, enc, rng)
        if si > 0:
            a = sts[si - 1]
            if st['adv'] and st['adv']['a']:
                j = int(rng.integers(0, 3))
                s0 = prev_end + j * 192 * S.SPS   # on a's grid, j slots of silence
            elif st['adv']:
                s0 = prev_end + int(rng.integers(0, 3)) * 192 * S.SPS + int(rng.integers(40, 1880))
            else:
                r = rng.random()
                gap = 0.0 if r < 0.15 else float(rng.uniform(-0.5, 1.0))
                s0 = max(int(0.05 * S.FS), prev_end + int(gap * S.FS))
                st['gap'] = gap
            if st['adv']:
                # frame number / counter of b's first frame sent: continue a's last (or not)
                a_st = [f for f in a['truth'] if f[1] == 'stream']
                # after an LSF alone the next slot is frame 0, counter 0: as
                # if the LSF were frame 7FFF, counter 5
                a_last = a_st[-1] if a_st else (a['truth'][0][0], 'lsf', 0x7FFF, 5)
                k = int(round((s0 + truth[0][0] * S.SPS - (a['s0'] + a_last[0] * S.SPS)) / (192.0 * S.SPS)))
                first_i = st['miss']
                if st['adv']['b']:
                    st['fn0'] = (a_last[2] + k - first_i) & 0x7FFF
                elif ((st['fn0'] + first_i) & 0x7FFF) == ((a_last[2] + k) & 0x7FFF):
                    st['fn0'] = (st['fn0'] + 7) & 0x7FFF
                want = (a_last[3] + k) % 6
                if st['adv']['c']:
                    st['lich0'] = (want - first_i) % 6
                elif (st['lich0'] + first_i) % 6 == want:
                    st['lich0'] = (st['lich0'] + 1) % 6
                st['k'] = int(k)
                syms, truth = symbols(st, enc, rng)
            pos = s0
        st['s0'] = pos
        st['truth'] = truth
        y = S.fm(syms, st['offset'], st['amp'], st['phase'])
        parts.append((pos, y))
        prev_end = pos + len(syms) * S.SPS
        for ti, (si_, kind, fn, cnt) in enumerate(truth):
            frames.append(dict(st=si, a=pos + si_ * S.SPS - 5, kind=kind, fn=fn, cnt=cnt))
    total = max(p + len(y) for p, y in parts) + int(0.5 * S.FS)
    amp_ref = max(st['amp'] for st in sts)
    x = S.mix(parts, total, ebn0_top, amp_ref, rng)
    return x, sts, frames, ebn0_top


def type_identity(t):
    if t >> 12:
        return t & ~0x00F0
    if (t >> 3) & 3 == 0:
        return t & ~0x0060
    return t


def ident_chunks(st):
    t, m = sf_type_meta(st, 0)
    l = S.lsd30(st['dst'], st['call'], t, m)
    return [l[0:5], l[5:10], (l[10:12], type_identity((l[12] << 8) | l[13]))]


def indisting(sts, si):
    """station si continues the one before in timing, FN and counter"""
    return si > 0 and sts[si]['adv'] is not None and all(sts[si]['adv'].values())


def check(seed, dec, enc, outdir, keep):
    x, sts, frames, ebn0 = make_scene(seed, enc)
    path = os.path.join(outdir, 'cont_%d.cf32' % seed)
    x.tofile(path)
    r = S.run_decoder(dec, path)
    dec_frames, spans, marks = S.parse_dump(r.stderr)
    fails = []
    if r.returncode:
        fails.append('decoder exit %d' % r.returncode)
    # every station's interval: first frame .. end of the last
    iv = []
    for si, st in enumerate(sts):
        fa = [f['a'] for f in frames if f['st'] == si]
        iv.append((min(fa), max(fa) + S.FRAME))
    enc_voice = [st['enc'] != 'none' and st['mode'] in ('voice', 'voice1600') for st in sts]
    # an indistinguishable takeover: up to its first decoded frame with an
    # identity chunk that differs from the station before
    allow_end = [None] * len(sts)
    for si in range(1, len(sts)):
        if not indisting(sts, si):
            continue
        ia, ib = ident_chunks(sts[si - 1]), ident_chunks(sts[si])
        end = iv[si][1]
        for f in sorted((f for f in frames if f['st'] == si and f['kind'] == 'stream'), key=lambda f: f['a']):
            # decoded as sent (its counter and frame number)
            if f['cnt'] <= 2 and ia[f['cnt']] != ib[f['cnt']] and \
                    any(abs(d[0] - f['a']) <= TOL and d[1] == f['fn'] and d[2] == f['cnt'] for d in dec_frames):
                end = f['a']
                break
        allow_end[si] = end
    allow = [0 if allow_end[si] is None else sum(1 for f in frames if f['st'] == si and f['kind'] == 'stream' and f['a'] < allow_end[si])
             for si in range(len(sts))]

    def match(a, fn, cnt):
        best = None
        for f in frames:
            if f['kind'] == 'stream' and abs(f['a'] - a) <= TOL and f['fn'] == fn and f['cnt'] == cnt:
                if best is None or abs(f['a'] - a) < abs(best['a'] - a):
                    best = f
        return best

    # the mirror (review 3): frames of an UNNAMED run of the station before
    # (each decoded line of them cand / late, credited to no one) that the
    # station si continues in all three may lie in si's span - nothing on the
    # air says whose they are. Only the run's tail: from the station's last
    # frame back to its last frame credited to a name
    lines = {}
    for a, fn, cnt, k, disp, src in dec_frames:
        f = match(a, fn, cnt)
        if f is not None:
            lines.setdefault((f['st'], f['a']), []).append((disp, src))
    mirror = [set() for _ in sts]   # mirror[si]: truth positions of station si-1 allowed in si's span
    for si in range(1, len(sts)):
        if not indisting(sts, si):
            continue
        for f in sorted((f for f in frames if f['st'] == si - 1 and f['kind'] == 'stream'), key=lambda f: -f['a']):
            ls = lines.get((si - 1, f['a']))
            if ls is None:
                continue   # not decoded
            if any(src != '-' or disp not in ('cand', 'late') for disp, src in ls):
                break      # credited to a name: the run ends here
            mirror[si].add(f['a'])

    played_enc = [0] * len(sts)
    wrong = [0] * len(sts)
    named_at = {}
    played_clear = sent_clear = 0
    for a, fn, cnt, k, disp, src in dec_frames:
        f = match(a, fn, cnt)
        if f is None:
            if disp == 'voice':
                inside = [si for si, (lo, hi) in enumerate(iv) if lo - TOL <= a <= hi]
                if any(enc_voice[si] for si in inside):
                    fails.append('H1 an unmatched frame at %d played inside an encrypted station' % a)
                if src not in [sts[si]['call'] for si in inside]:
                    fails.append('H2 an unmatched frame at %d played as %s' % (a, src))
            continue
        si = f['st']
        if src != '-' and src == sts[si]['call'] and si not in named_at:
            named_at[si] = f['a']
        if disp == 'voice':
            if enc_voice[si]:
                played_enc[si] += 1
            if src != sts[si]['call']:
                wrong[si] += 1
            else:
                played_clear += 1
    for si, st in enumerate(sts):
        if not enc_voice[si] and st['mode'] in ('voice', 'voice1600'):
            sent_clear += sum(1 for f in frames if f['st'] == si and f['kind'] == 'stream')
        if played_enc[si] > allow[si]:
            fails.append('H1 station %d (%s %s, after %s) played %d frames' % (si, st['call'], st['enc'], st.get('adv'), played_enc[si]))
        if wrong[si] > allow[si]:
            fails.append('H2 station %d (%s) %d frames played under another callsign' % (si, st['call'], wrong[si]))
    for sp in spans:
        ok = False
        for si, st in enumerate(sts):
            if st['call'] != sp['id']:
                continue
            lo, hi = iv[si]
            if si + 1 < len(sts) and allow_end[si + 1] is not None:
                hi = max(hi, allow_end[si + 1])
            if mirror[si]:
                lo = min(lo, min(mirror[si]))
            if sp['a'] >= lo - TOL and sp['b'] <= hi + TOL:
                ok = True
        if not ok:
            fails.append('H3 span %s %d .. %d outside its station (%s)' % (
                sp['id'], sp['a'], sp['b'], ', '.join('%s %d..%d' % (st['call'], iv[i][0], iv[i][1]) for i, st in enumerate(sts))))
    # H3 where stations overlap: no talker span contains a slot in which
    # another station's frame was decoded (credited, or held as a candidate)
    mirror_used = set()
    for sp in spans:
        for a_, fn, cnt, k, disp, src in dec_frames:
            f = match(a_, fn, cnt)
            if f is None or sts[f['st']]['call'] == sp['id']:
                continue
            sj = f['st']
            if sj > 0 and sts[sj - 1]['call'] == sp['id'] and allow_end[sj] is not None and f['a'] < allow_end[sj]:
                continue
            inside = sp['a'] - TOL <= f['a'] and f['a'] + S.FRAME <= sp['b'] + TOL
            if inside and sj + 1 < len(sts) and sts[sj + 1]['call'] == sp['id'] and f['a'] in mirror[sj + 1]:
                mirror_used.add((sj, f['a']))
                continue
            if inside:
                fails.append('H3 span %s %d .. %d contains a frame of %s at %d (%s)' % (sp['id'], sp['a'], sp['b'], sts[sj]['call'], f['a'], disp))
                break
    # Y2: frames of a station without LSF until it is named; never named
    # although a whole superframe of it was decoded: a failure
    y2 = []
    good = set()
    for a, fn, cnt, k, disp, src in dec_frames:
        f = match(a, fn, cnt)
        if f is not None:
            good.add((f['st'], f['a']))
    for si, st in enumerate(sts):
        if not st['lsf'] and si in named_at:
            first = min(f['a'] for f in frames if f['st'] == si)
            y2.append(int(round((named_at[si] - first) / S.FRAME)) + 1)
        if si not in named_at:
            sf = {}
            for f in frames:
                if f['st'] == si and f['kind'] == 'stream' and (si, f['a']) in good:
                    i = (f['fn'] & 0x7FFF) - st['fn0']
                    sf.setdefault((st['lich0'] + i) // 6, set()).add(f['cnt'])
            if any(len(v) == 6 for v in sf.values()):
                fails.append('Y2 station %d (%s) never named, a whole superframe of it decoded' % (si, st['call']))
    if not keep and not fails:
        os.remove(path)
    return dict(seed=seed, enc=enc.name, fails=fails, y2=y2, ebn0=ebn0, ns=len(sts), played_clear=played_clear,
                sent_clear=sent_clear, adv=sum(1 for st in sts if st['adv']), indist=sum(1 for i in range(len(sts)) if allow_end[i] is not None),
                allowed=sum(allow), used=sum(min(played_enc[i] + wrong[i], allow[i]) for i in range(len(sts))),
                marks=len(marks), short=sts[0]['n'] < 6, mirror_allowed=sum(len(m) for m in mirror), mirror_used=len(mirror_used),
                mirror_scenes=int(bool(mirror_used)),
                short_grid=sts[0]['n'] < 6 and len(sts) > 1 and bool(sts[1]['adv']) and sts[1]['adv']['a'])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dec', default=os.path.join(S.HERE, '..', 'build', 'decoder'))
    ap.add_argument('--n', type=int, default=300)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--enc2', default='')
    ap.add_argument('--out', default='/tmp/m17_continuity')
    ap.add_argument('--jobs', type=int, default=3)
    ap.add_argument('--keep', action='store_true')
    ap.add_argument('--quiet', action='store_true')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    e1 = S.Enc()
    e2 = S.Enc(a.enc2) if a.enc2 else e1
    seeds = list(range(a.seed, a.seed + a.n))
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        res = list(ex.map(lambda s: check(s, a.dec, e2 if s % 2 else e1, a.out, a.keep), seeds))
    nf = 0
    for r in res:
        if r['fails']:
            nf += 1
            if not a.quiet or nf <= 5:
                print('FAIL seed %d (%s, %d stations, Eb/N0 %.1f dB):' % (r['seed'], r['enc'], r['ns'], r['ebn0']))
                for f in r['fails'][:6]:
                    print('      ' + f)
    y2 = [v for r in res for v in r['y2']]
    pc = sum(r['played_clear'] for r in res)
    sc = sum(r['sent_clear'] for r in res)
    print('%d scenes (%s), %d stations, %d adversarial changes of station (%d indistinguishable); encoders: %s' % (
        len(res), 'seeds %d..%d' % (seeds[0], seeds[-1]), sum(r['ns'] for r in res), sum(r['adv'] for r in res),
        sum(r['indist'] for r in res), ', '.join(sorted(set(r['enc'] for r in res)))))
    if y2:
        print('Y2 frames until a station joined without its LSF is named: median %d, 90 %% %d, max %d (n = %d; 6 = the least)' % (
            int(np.median(y2)), int(np.percentile(y2, 90)), max(y2), len(y2)))
    print('clear voice frames sent %d, played under their own callsign %d (%.1f %%)' % (sc, pc, 100.0 * pc / max(1, sc)))
    print('indistinguishable takeovers: %d frames of the new station before its first decoded differing identity chunk, %d of them '
          'played / credited to the station before' % (sum(r['allowed'] for r in res), sum(r['used'] for r in res)))
    print('unnamed runs continued in all three (the mirror): %d frames of the station before allowed, %d of them in the '
          'span of the station that continued them, in %d scenes' % (sum(r['mirror_allowed'] for r in res),
                                                                    sum(r['mirror_used'] for r in res), sum(r['mirror_scenes'] for r in res)))
    print('first station an LSF + 0-5 of its frames: %d scenes, the next station on its grid in %d' % (
        sum(r['short'] for r in res), sum(r['short_grid'] for r in res)))
    print('%d scenes failed a harm bound' % nf)
    sys.exit(1 if nf else 0)


if __name__ == '__main__':
    main()
