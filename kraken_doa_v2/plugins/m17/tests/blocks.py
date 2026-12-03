#!/usr/bin/env python3
"""F2 of the second review (2026-12-04): every decision is made in stream
time, so the decoder's output must not depend on where the host's blocks
end. Each file is decoded with the input handed over in blocks of 480
samples (the host's 10 ms, the reference), 1, 7, 4800, 65536 and random
1..65536 (plugin_host's KRAKEN_FILE_BLOCK); compared: the facts, talkers,
table and map (stdout without the host's event lines: their times and the
host's dedup of repeated events run on its own block-granular clock), every
KRAKEN_M17_DUMP line - the plugin's events before the dedup (M17-EVENT)
included - and the audio written, byte for byte.

Files: random takeover scenes of tests/continuity.py's envelope (stations
in turn, with and without LSF, adversarial changes, frames lost) and one of
each generator mode (voice 3200 / 1600, data, packet, BERT, late join,
signed, v3 draft, GNSS / text META), and transmissions that stop without
end of stream or EoT followed by others 0.9 .. 1.6 s later (the 1 s rule:
after more than 1 s the next frame starts a transmission at once, never
held as a candidate; and a transmission over it ends "signal lost", not by
the next one), the same before a packet and BERT, and calls with 5 / 20 / 24 frames lost in a row, the
last also with the frames after it 9 samples late (one call: up to 25 slots
the stream goes on, and the 1 s rule must not end it before the frame after
the hole is decoded).

  blocks.py [--dec DECODER] [--n 12] [--seed 1] [--out DIR]   exit 1 on a difference"""
import argparse
import concurrent.futures as cf
import hashlib
import os
import re
import subprocess
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scene as S  # noqa: E402
import continuity as C  # noqa: E402

BLOCKS = ['480', '1', '7', '4800', '65536', 'random:1', 'random:2']
GEN = os.path.join(S.HERE, '..', 'tools', 'm17_gen.py')
MODES = [
    ['--src', 'ZL1VCE', '--text', 'blocks'],
    ['--src', 'ZL2VCE', '--mode', 'voice1600', '--data', 'blocks data'],
    ['--src', 'ZL3DAT', '--mode', 'data'],
    ['--src', 'ZL4PKT', '--mode', 'packet', '--sms', 'a packet over several frames, 25 bytes each, for the block test'],
    ['--src', 'ZL5BRT', '--mode', 'bert'],
    ['--src', 'ZL6LTE', '--late', '9', '--gps', '-41.29,174.78,30,0,90'],
    ['--src', 'ZL7SGN', '--signed', '1'],
    ['--src', 'ZL8VTH', '--v3', '1', '--text', 'v3 draft'],
    ['--src', 'ZL9ENC', '--enc', 'aes256', '--eot', '0'],
]


def norm(out):
    """stdout without what the host decides by its own (block-granular)
    clock: the event times and its event dedup - the plugin's events are
    compared before the dedup, as the dump's M17-EVENT lines"""
    keep = []
    for l in out.splitlines():
        if 'decode time' in l or re.match(r'^\S+ [\d.]+: ', l) or re.match(r'^events: \d+$', l):
            continue
        if re.match(r'^\[\s*[\d.]+ s\] [^(]', l):
            continue   # a plugin event (talker and voice lines stay)
        l = re.sub(r'^\[\s*[\d.]+ s\] ', '', l)
        l = re.sub(r'\(first at [\d.]+ s\)', '', l)
        l = re.sub(r' -> \S+\.wav$', ' -> WAV', l)
        keep.append(l)
    return '\n'.join(keep)


def decode(dec, path, blk, wav):
    env = dict(os.environ, KRAKEN_M17_DUMP='1', KRAKEN_FILE_BLOCK=blk)
    r = subprocess.run([dec, '--file', path, '--rate', '48000', '--audio', wav], env=env, capture_output=True, text=True)
    dump = '\n'.join(l for l in r.stderr.splitlines() if l.startswith('M17-'))
    audio = hashlib.md5(open(wav, 'rb').read()).hexdigest() if os.path.exists(wav) else '-'
    if os.path.exists(wav):
        os.remove(wav)
    return r.returncode, norm(r.stdout), dump, audio


def no_late_cand(dump):
    """the 1 s rule at the frame (gap_end): a stream frame more than GAP
    after every frame before it (taken or held) is never held as a
    candidate - what was before is over, it starts a new transmission"""
    last_b, bad = None, []
    for l in dump.splitlines():
        m = re.match(r'M17-FRAME kind=\w+ a=-?\d+ b=(-?\d+)', l)
        if m:   # an LSF, packet or BERT frame
            last_b = int(m.group(1)) if last_b is None else max(last_b, int(m.group(1)))
            continue
        m = re.match(r'M17-SF a=(-?\d+) .*disp=(\w+)', l)
        if not m:
            continue
        a, disp = int(m.group(1)), m.group(2)
        if disp == 'cand' and last_b is not None and a - last_b > 48000:
            bad.append('a frame at %d, %d samples after the last, held as a candidate' % (a, a - last_b))
        last_b = a + 1920 if last_b is None else max(last_b, a + 1920)
    return bad[:1]


def ends_by_gap(dump):
    """the 1 s rule comes first at every frame (stream, LSF, packet, BERT):
    a transmission whose last frame ended more than GAP before the frame
    being handled ends "signal lost" - never "a new transmission" /
    "another mode" / "another transmission" by that frame. (An LSF /
    packet / BERT frame's dump line comes before the end it causes, a
    stream frame's after it.)"""
    last_b = prev_b = frame_a = None
    after_frame, pend, bad = False, None, []
    for l in dump.splitlines():
        m = re.match(r'M17-FRAME kind=\w+ a=(-?\d+) b=(-?\d+)', l)
        ms = re.match(r'M17-SF a=(-?\d+) ', l)
        if m or ms:
            a = int((m or ms).group(1))
            b = int(m.group(2)) if m else a + 1920
            if pend is not None:
                if pend[1] is not None and a - pend[1] > 48000:
                    bad.append('ended "%s" by a frame %d samples after its last' % (pend[0], a - pend[1]))
                pend = None
            prev_b, frame_a = last_b, a
            if 'disp=cand' not in l:
                last_b = b if last_b is None else max(last_b, b)
            after_frame = bool(m)
            continue
        if l.startswith(('M17-TRY', 'M17-ACQ')):
            continue
        e = re.match(r'M17-EVENT dedup=\S+ (?:Call|Stream) ended.*, (a new transmission|another mode|another transmission)\)$', l)
        if e:
            if after_frame:
                if prev_b is not None and frame_a - prev_b > 48000:
                    bad.append('ended "%s" by a frame %d samples after its last' % (e.group(1), frame_a - prev_b))
            else:
                pend = (e.group(1), last_b)
        after_frame = False
    return bad[:1]


def one(job):
    name, path, dec, out, want = job
    ref = None
    diffs = []
    for blk in BLOCKS:
        rc, o, d, a = decode(dec, path, blk, os.path.join(out, '%s_%s.wav' % (name.split()[0], blk.replace(':', ''))))
        if rc:
            diffs.append('blocks %s: exit %d' % (blk, rc))
        if ref is None:
            ref = (o, d, a)
            continue
        what = [w for w, x, y in (('output', o, ref[0]), ('dump', d, ref[1]), ('audio', a, ref[2])) if x != y]
        if what:
            diffs.append('blocks %s: %s differ' % (blk, ', '.join(what)))
    diffs += no_late_cand(ref[1]) + ends_by_gap(ref[1])
    if want:
        diffs += want(ref[0], ref[1])
    os.remove(path)
    if os.path.exists(path[:-5] + '.json'):
        os.remove(path[:-5] + '.json')
    return name, diffs, ref[1].count('M17-SF ')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dec', default=os.path.join(S.HERE, '..', 'build', 'decoder'))
    ap.add_argument('--n', type=int, default=12)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--out', default='/tmp/m17_blocks')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    dec = os.path.abspath(a.dec)
    jobs = []
    for s in range(a.seed, a.seed + a.n):
        x, _, _, _ = C.make_scene(s, S.Enc())
        p = os.path.join(a.out, 'scene_%d.cf32' % s)
        x.tofile(p)
        jobs.append(('scene_%d' % s, p, dec, a.out, None))
    for i, m in enumerate(MODES):
        p = os.path.join(a.out, 'mode_%d.cf32' % i)
        subprocess.run([sys.executable, GEN, p, '--seed', str(30 + i), '--at', '0.3', '--dur', '2.5'] + m, check=True,
                       capture_output=True)
        jobs.append(('mode_%d %s' % (i, m[1]), p, dec, a.out, None))
    # the 1 s rule: transmissions that stop without end of stream / EoT and
    # another (joined late, or with its LSF) after 0.9 .. 1.6 s of silence
    for i, gap in enumerate((0.9, 0.97, 1.0, 1.03, 1.1, 1.3, 1.6)):
        p = os.path.join(a.out, 'gap_%d.cf32' % i)
        t2 = 0.3 + 1.5 + gap
        subprocess.run([sys.executable, GEN, p, '--seed', str(50 + i),
                        '--at', '0.3', '--dur', '1.5', '--src', 'ZL1GAP', '--eot', '0', '--eos', '0',
                        '--at', '%.3f' % t2, '--dur', '1.5', '--src', 'ZL2GAP', '--eot', '0', '--eos', '0'] +
                       (['--late', '2'] if i % 2 == 0 else []) +
                       ['--at', '%.3f' % (t2 + 1.5 + gap), '--dur', '1.2', '--src', 'ZL3GAP', '--enc', 'aes128', '--late', '3'],
                       check=True, capture_output=True)
        jobs.append(('gap_%d %.2fs' % (i, gap), p, dec, a.out, None))
    # the 1 s rule at an LSF and a BERT frame: a stream that stops without
    # an end, then 0.97 / 1.03 / 1.1 s from its last frame to the next frame
    # a packet (its LSF) or BERT. (Packet frames are decoded only on the grid
    # after their LSF - the packet sync word is BERT's inverted - so the
    # packet path never meets another transmission)
    for i, (what, g) in enumerate([(w, g) for w in ('packet', 'bert') for g in (0.97, 1.03, 1.1)]):
        p = os.path.join(a.out, 'gapm_%d.cf32' % i)
        at2 = 1.906667 + g - 0.0433   # the next frame starts 0.0433 s after --at
        m = ['--mode', 'packet', '--sms', 'the 1 s rule at a packet, several frames long: ' + 'x' * 40] if what != 'bert' else \
            ['--mode', 'bert', '--dur', '1.0']
        subprocess.run([sys.executable, GEN, p, '--seed', str(80 + i), '--at', '0.3', '--dur', '1.5', '--src', 'ZL1GAP', '--eot', '0',
                        '--eos', '0', '--at', '%.4f' % at2, '--src', 'ZL4NXT'] + m, check=True, capture_output=True)
        jobs.append(('gapm_%d %s %.2fs' % (i, what, g), p, dec, a.out, None))
    # frames lost inside one call: up to 24 in a row (k = 25, 1 s) it goes on
    for i, (hole, shift) in enumerate(((5, 0), (20, 0), (24, 0), (24, 9))):
        p = os.path.join(a.out, 'hole_%d.cf32' % i)
        subprocess.run([sys.executable, GEN, p, '--seed', str(70 + i), '--at', '0.3', '--dur', '2.8', '--src', 'ZL4HLE'],
                       check=True, capture_output=True)
        x = np.fromfile(p, dtype=np.complex64)
        t0 = int((0.3 + 0.08 + 20 * 0.04) * S.FS)
        # (the frames' own samples only: the frames either side stay whole)
        x[t0 + 100:t0 + hole * S.FRAME - 100] = (0.01 * np.random.default_rng(i).standard_normal(hole * S.FRAME - 200)).astype(np.complex64)
        # the frames after it 9 samples late (within (a)'s 5 + 25/4 at k = 25):
        # the 1 s rule must not end the call before that frame is decoded
        x = np.concatenate([x[:t0 + hole * S.FRAME], np.zeros(shift, np.complex64), x[t0 + hole * S.FRAME:]])
        x.tofile(p)

        def one_call(o, d, hole=hole):
            ends = [l for l in d.splitlines() if re.match(r'M17-EVENT dedup=\S+ Call ended: ZL4HLE', l)]
            ok = len(ends) == 1 and re.search(r'\b%d lost' % hole, ends[0])
            return [] if ok else ['%d frames lost: %s' % (hole, ends)]
        jobs.append(('hole_%d %d frames%s' % (i, hole, ' +%d' % shift if shift else ''), p, dec, a.out, one_call))
    with cf.ThreadPoolExecutor(3) as ex:
        res = list(ex.map(one, jobs))
    bad = 0
    for name, diffs, nsf in res:
        print('%-4s %-22s %4d stream frames%s' % ('FAIL' if diffs else 'ok', name, nsf, ('  ' + '; '.join(diffs)) if diffs else ''))
        bad += bool(diffs)
    print('%d files x %d block sizes (%s): %d differ' % (len(res), len(BLOCKS), ', '.join(BLOCKS), bad))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
