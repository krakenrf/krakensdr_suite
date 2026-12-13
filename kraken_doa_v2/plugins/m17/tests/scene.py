"""Shared parts of the M17 receiver tests (plugins/m17/tests): scenes of
several stations on one frequency, built from the frame encoder of
tools/m17_gen.py or of a second, independent encoder module (--enc2
PATH.py: lsf_frame(lsf30), stream_frame(lsf30, cnt, fn, payload16), eot()
with the same meaning), modulated here (RRC 0.5, FM, per station level and
carrier offset), with the truth of every frame; and the decoder run with
KRAKEN_M17_DUMP=1, its frame / span lines parsed.

The truth of a frame: `a` = the input sample half a symbol before the
centre of its first sync symbol - what the receiver calls frame_a_."""
import importlib.util
import os
import re
import subprocess

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
SPS = 10
FS = 48000.0
FRAME = 1920
ALPHA = ' ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.'


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


G = load(os.path.join(HERE, '..', 'tools', 'm17_gen.py'), 'm17_gen')


class Enc:
    """frame symbols from one encoder module"""

    def __init__(self, path=None):
        self.m = load(path, 'enc2') if path else G
        self.name = os.path.basename(path) if path else 'm17_gen.py'

    def lsf(self, lsf30):
        return list(self.m.lsf_frame(bytes(lsf30)))

    def stream(self, lsf30, cnt, fn, pay):
        return list(self.m.stream_frame(bytes(lsf30), cnt, fn, bytes(pay)))

    def eot(self):
        return list(self.m.eot())


def preamble():
    return [3, -3] * 96


def type_v2(mode, enc, meta, can=0, signed=0):
    """mode voice / voice1600 / data; enc none / scr8.. / aes128..; meta text / gnss / ecd (clear only)"""
    dt = {'voice': 2, 'voice1600': 3, 'data': 1}[mode]
    et, sub = G.ENC[enc]
    if et == 0:
        sub = {'none': 0, 'text': 0, 'gnss': 1, 'ecd': 2}[meta]
    return 1 | (dt << 1) | (et << 3) | (sub << 5) | ((can & 15) << 7) | ((signed & 1) << 11)


def type_v3(mode, enc, meta, can=0, signed=0):
    pay = {'voice': 2, 'data': 1}[mode]
    m = {'none': 0, 'gnss': 1, 'ecd': 2, 'text': 3, 'iv': 15}[meta]
    return (pay << 12) | (G.ENC3[enc] << 9) | ((signed & 1) << 8) | (m << 4) | (can & 15)


def lsd30(dst, src, typ, meta14):
    b = G.addr6(dst) + G.addr6(src) + typ.to_bytes(2, 'big') + bytes(meta14)
    return b + G.crc16(b).to_bytes(2, 'big')


def rrc():
    h = G.rrc(SPS, 8, 0.5)
    return h * SPS / h.sum()


H = rrc()


def fm(syms, offset_hz, amp, phase):
    up = np.zeros(len(syms) * SPS)
    up[::SPS] = syms
    f = np.convolve(up, H, 'same') * 800.0 + offset_hz
    return amp * np.exp(1j * (phase + 2 * np.pi * np.cumsum(f) / FS))


def mix(parts, total, ebn0_ref_db, amp_ref, rng):
    """parts: (sample start of symbol 0, complex signal); noise for Eb/N0 =
    ebn0_ref_db at amplitude amp_ref"""
    x = np.zeros(total, np.complex128)
    for s0, y in parts:
        n = min(len(y), total - s0)
        x[s0:s0 + n] += y[:n]
    s2 = amp_ref ** 2 * FS / (9600.0 * 10 ** (ebn0_ref_db / 10))
    x += np.sqrt(s2 / 2) * (rng.standard_normal(total) + 1j * rng.standard_normal(total))
    return x.astype(np.complex64)


def callsign(rng, used):
    while True:
        n = int(rng.integers(4, 7))
        s = ''.join(ALPHA[int(rng.integers(1, 27))] if i < 2 or i > 2 else ALPHA[int(rng.integers(27, 37))] for i in range(n))
        if s not in used:
            used.add(s)
            return s


DUMP_SF = re.compile(r'^M17-SF a=(-?\d+) fn=(\d+) cnt=(\d+) k=(\d+) disp=(\w+) src=(.*)$')
DUMP_SPAN = re.compile(r'^M17-SPAN id=(.*) a=(-?\d+) b=(-?\d+)$')
DUMP_END = re.compile(r'^M17-SPANEND id=(.*) b=(-?\d+)$')


def run_decoder(dec, path, extra_env=None):
    env = dict(os.environ, KRAKEN_M17_DUMP='1', KRAKEN_CODEC2_LIB='none')
    if extra_env:
        env.update(extra_env)
    r = subprocess.run([dec, '--file', path, '--rate', '48000', '--audio', '/dev/null'], env=env, capture_output=True, text=True,
                       timeout=1800)
    return r


def parse_dump(stderr):
    """frames: [(a, fn, cnt, k, disp, src)]; spans: [dict(id, a, b, ended)]
    (one per transmission: the SPAN lines of one (id, a) until its SPANEND)"""
    frames, spans, marks = [], [], []
    cur = None
    for l in stderr.splitlines():
        m = DUMP_SF.match(l)
        if m:
            frames.append((int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4)), m.group(5), m.group(6)))
            continue
        m = DUMP_SPAN.match(l)
        if m:
            i, a, b = m.group(1), int(m.group(2)), int(m.group(3))
            if cur is None or cur['id'] != i or cur['a'] != a:
                if cur is not None and not cur['ended']:
                    cur['ended'] = True   # the host cuts it at the next id
                cur = dict(id=i, a=a, b=b, ended=False)
                spans.append(cur)
            cur['b'] = max(cur['b'], b)
            continue
        m = DUMP_END.match(l)
        if m and cur is not None and cur['id'] == m.group(1):
            cur['b'] = int(m.group(2))
            cur['ended'] = True
            cur = None
            continue
        for k in ('M17-SUSPECT', 'M17-CLEAR', 'M17-CONFIRM', 'M17-BREAK'):
            if l.startswith(k):
                marks.append((k, int(re.search(r'a=(-?\d+)', l).group(1))))
    return frames, spans, marks
