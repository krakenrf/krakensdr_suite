#!/usr/bin/env python3
"""M17 test transmissions, written from the M17 Protocol Specification
Part I - Air Interface (v2.1.1; TYPE / text of the v3.0.0 draft with --v3):
4FSK 4800 symbols/s, +-800 / +-2400 Hz, root raised cosine alpha 0.5, 40 ms
frames of 8 sync + 184 payload symbols. A stream as on the air: preamble,
link setup frame (LSF), stream frames (frame number, LICH chunk of the link
setup data, 16 bytes of payload), End of Transmission; packet mode: preamble,
LSF, packet frames; BERT: BERT preamble, BERT frames (PRBS9). Every payload:
convolutional code K=5 (G1 = 1+D^3+D^4, G2 = 1+D+D^2+D^4), puncturing P1 /
P2 / P3, quadratic permutation interleaver, randomizer; LICH: Golay(24,12).

  m17_gen.py OUT.cf32 [--rate 48000] [--seed 7]
             --at T --dur S --src CALL [--dst CALL] [--mode MODE]
             [--can N] [--enc none|scr8|scr16|scr24|aes128|aes192|aes256]
             [--text "..."] [--gps LAT,LON[,ALT_M[,KMH,BEARING]]] [--station N]
             [--orig CALL --refl CALL] [--late N] [--signed 1] [--v3 1]
             [--sms "..."] [--data "..."] [--audio SPEECH.wav] [--eot 0] [--eos 0]
             [--at ... (next transmission)]

  --mode voice     stream, Codec 2 3200 (default)
         voice1600 stream, Codec 2 1600 + 8 data bytes a frame (--data)
         data      stream of data (--data, 16 bytes a frame)
         packet    packet mode: one packet (--sms text, else --data bytes)
         bert      BERT preamble + PRBS9 frames for --dur
  --enc            TYPE encryption (v2: scrambler 8 / 16 / 24 bit, AES with
                   its key length); the payload is random bits (no key) and
                   with AES the META field carries a random nonce
  --text           META text (v2: up to 4 blocks of 13 bytes, block i sent
                   in superframe i mod n; v3: up to 15 blocks)
  --gps            META GNSS data (v2 layout), sent in every superframe
  --orig / --refl  META extended callsign data (originator, reflector)
  --late N         no preamble / LSF and the first N stream frames: the
                   receiver joins late and must read the LICH
  --signed 1       TYPE signed: after the voice an Authentication Frame (FN
                   7FFB) and 4 signature frames (7FFC, 7FFD, 7FFE, FFFF) of
                   random bytes (not a real signature)
  --v3 1           the v3.0.0 draft's TYPE layout (payload nibble 2 / 1 / F,
                   encryption 1-6, META type 1-3) and text control byte
  --audio WAV      the speech to encode (mono 16-bit, any rate: resampled to
                   8 kHz, looped); default a synthetic voice (vowels with a
                   moving pitch)
  --eot 0          no End of Transmission pattern at the end
  --eos 0          no end-of-stream bit in the last frame's number (with
                   --eot 0: a transmission that stops, as when another
                   station takes over the channel)
Per-transmission options given before the first --at are defaults for all.

Voice: the system's libcodec2 through ctypes (KRAKEN_CODEC2_LIB as the
plugin: a path, or none / off), Codec 2 3200 (two 8-byte frames of 20 ms a
stream frame) or 1600 (one 8-byte frame of 40 ms). Without the library the
voice bytes are seeded random bits (the receiver still decodes everything
else). The sidecar OUT.json lists every frame (t = the first sync symbol's
centre, seconds from the file start) with its Codec 2 bytes, so a test can
compare the receiver's audio with the library's own decode.

Bit / symbol order: MSB first; dibit 01 = +3, 00 = +1, 10 = -1, 11 = -3
(spec "Symbol mapping"). The transmit filter is scaled to unit gain per
symbol and the deviation is 800 Hz per level unit.
"""
import ctypes
import ctypes.util
import json
import os
import sys

import numpy as np

RATE = 48000.0
SPS = 10              # samples per symbol at 48 kHz (4800 symbols/s)
DEV = 800.0           # Hz per level unit: +-1 = +-800 Hz, +-3 = +-2400 Hz
PAD = 16              # symbols of unmodulated carrier before / after a transmission

SYNC = {'lsf': 0x55F7, 'stream': 0xFF5D, 'packet': 0x75FF, 'bert': 0xDF55}
EOT = 0x555D
RANDOMIZER = bytes([0xD6, 0xB5, 0xE2, 0x30, 0x82, 0xFF, 0x84, 0x62, 0xBA, 0x4E, 0x96, 0x90, 0xD8, 0x98, 0xDD, 0x5D,
                    0x0C, 0xC8, 0x52, 0x43, 0x91, 0x1D, 0xF8, 0x6E, 0x68, 0x2F, 0x35, 0xDA, 0x14, 0xEA, 0xCD, 0x76,
                    0x19, 0x8D, 0xD5, 0x80, 0xD1, 0x33, 0x87, 0x13, 0x57, 0x18, 0x2D, 0x29, 0x78, 0xC3])
P1 = [1] + [1, 0, 1, 1] * 15
P2 = [1] * 11 + [0]
P3 = [1] * 7 + [0]
# Golay(24,12): the parity part of the generator matrix's rows (data bit 11 first)
GOLAY_P = [0xC75, 0x63B, 0xF68, 0x7B4, 0x3DA, 0xD99, 0x6CD, 0x367, 0xDC6, 0xA97, 0x93E, 0x8EB]
SYM = {0b01: 3, 0b00: 1, 0b10: -1, 0b11: -3}
ALPHABET = ' ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-/.'


def bits_of(data, n=None):
    b = []
    for x in data:
        b += [(x >> (7 - i)) & 1 for i in range(8)]
    return b if n is None else b[:n]


def bytes_of(bits):
    out = bytearray()
    for i in range(0, len(bits), 8):
        v = 0
        for b in bits[i:i + 8]:
            v = (v << 1) | b
        out.append(v)
    return bytes(out)


def crc16(data):
    # CRC-16, polynomial 0x5935, initial value 0xFFFF, MSB first, no final XOR
    c = 0xFFFF
    for x in data:
        c ^= x << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x5935) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


def addr(call):
    # base 40, the first character in the least significant digit
    if call.upper() == 'BROADCAST':
        return 0xFFFFFFFFFFFF
    v = 0
    for ch in reversed(call.upper().rstrip(' ')):
        v = v * 40 + ALPHABET.index(ch)
    return v


def addr6(call):
    return addr(call).to_bytes(6, 'big')


def conv(bits, pattern, keep=None):
    x = list(bits) + [0, 0, 0, 0]
    d = [0] * 5
    out = []
    for b in x:
        d = [b] + d[:4]
        out.append(d[0] ^ d[3] ^ d[4])
        out.append(d[0] ^ d[1] ^ d[2] ^ d[4])
    p = [v for j, v in enumerate(out) if pattern[j % len(pattern)]]
    return p if keep is None else p[:keep]


def golay(m12):
    p = 0
    for i in range(12):
        if (m12 >> (11 - i)) & 1:
            p ^= GOLAY_P[i]
    return (m12 << 12) | p


def finish(t3):
    # interleave (QPP: pi(x) = (45 x + 92 x^2) mod 368) and randomize
    assert len(t3) == 368
    t4 = [0] * 368
    for x in range(368):
        t4[(45 * x + 92 * x * x) % 368] = t3[x]
    r = bits_of(RANDOMIZER)
    return [b ^ r[i] for i, b in enumerate(t4)]


def word_syms(w):
    return [SYM[(w >> (14 - 2 * k)) & 3] for k in range(8)]


def bits_syms(bits):
    return [SYM[(bits[2 * k] << 1) | bits[2 * k + 1]] for k in range(len(bits) // 2)]


def frame(kind, t3):
    return word_syms(SYNC[kind]) + bits_syms(finish(t3))


def lsf_frame(lsd):
    return frame('lsf', conv(bits_of(lsd), P1))


def stream_frame(lsd, cnt, fn, payload):
    lich = bits_of(lsd[5 * cnt:5 * cnt + 5]) + [(cnt >> 2) & 1, (cnt >> 1) & 1, cnt & 1, 0, 0, 0, 0, 0]
    l96 = []
    for w in range(4):
        v = 0
        for b in lich[12 * w:12 * w + 12]:
            v = (v << 1) | b
        cw = golay(v)
        l96 += [(cw >> (23 - i)) & 1 for i in range(24)]
    return frame('stream', l96 + conv(bits_of(fn.to_bytes(2, 'big') + payload), P2))


def packet_frame(chunk25, eof, counter):
    b = bits_of(chunk25) + [1 if eof else 0] + [(counter >> (4 - i)) & 1 for i in range(5)]
    return frame('packet', conv(b, P3))


def preamble(bert=False):
    s = [-3, 3] if bert else [3, -3]
    return s * 96


def eot():
    return word_syms(EOT) * 24


# --- TYPE / META -------------------------------------------------------------------
ENC = {'none': (0, 0), 'scr8': (1, 0), 'scr16': (1, 1), 'scr24': (1, 2), 'aes128': (2, 0), 'aes192': (2, 1),
       'aes256': (2, 2)}
ENC3 = {'none': 0, 'scr8': 1, 'scr16': 2, 'scr24': 3, 'aes128': 4, 'aes192': 5, 'aes256': 6}


def type_field(c, meta_kind):
    mode = c['mode']
    if c['v3']:
        pay = {'voice': 2, 'data': 1, 'packet': 0xF}[mode]
        meta = {'none': 0, 'gnss': 1, 'ecd': 2, 'text': 3, 'iv': 0xF}[meta_kind]
        return (pay << 12) | (ENC3[c['enc']] << 9) | ((1 if c['signed'] else 0) << 8) | (meta << 4) | (c['can'] & 0xF)
    ps = 0 if mode == 'packet' else 1
    dt = {'voice': 2, 'voice1600': 3, 'data': 1, 'packet': 0}[mode]   # packet mode: data type reserved (0)
    et, sub = ENC[c['enc']]
    if et == 0:
        sub = {'none': 0, 'text': 0, 'gnss': 1, 'ecd': 2}[meta_kind]
    return ps | (dt << 1) | (et << 3) | (sub << 5) | ((c['can'] & 0xF) << 7) | ((1 if c['signed'] else 0) << 11)


def text_blocks(text, v3):
    t = text.encode('utf-8')
    nmax = 15 if v3 else 4
    n = max(1, min(nmax, (len(t) + 12) // 13))
    t = t[:13 * n]
    blocks = []
    for i in range(n):
        body = t[13 * i:13 * i + 13]
        body = body + (b'\0' if v3 else b' ') * (13 - len(body))
        ctrl = (n << 4) | (i + 1) if v3 else (((1 << n) - 1) << 4) | (1 << i)
        blocks.append(bytes([ctrl]) + body)
    return blocks


def gnss_meta(gps, station):
    v = [float(x) for x in gps.split(',')]
    lat, lon = v[0], v[1]
    valid = 8
    alt = spd = brg = 0
    if len(v) >= 3:
        valid |= 4
        alt = int(round((v[2] + 500) * 2))
    if len(v) >= 5:
        valid |= 2
        spd, brg = int(round(v[3] * 2)), int(round(v[4])) % 360
    la = int(round(lat / 90.0 * 8388607)) & 0xFFFFFF
    lo = int(round(lon / 180.0 * 8388607)) & 0xFFFFFF
    # no radius (its validity bit and value 0)
    m = bytes([(1 << 4) | (station & 0xF), (valid << 4) | (brg >> 8), brg & 0xFF,
               la >> 16, (la >> 8) & 0xFF, la & 0xFF, lo >> 16, (lo >> 8) & 0xFF, lo & 0xFF,
               alt >> 8, alt & 0xFF, spd >> 4, (spd & 0xF) << 4, 0])
    return m


def lsd(c, meta_kind, meta14):
    b = addr6(c['dst']) + addr6(c['src']) + type_field(c, meta_kind).to_bytes(2, 'big') + meta14
    return b + crc16(b).to_bytes(2, 'big')


# --- Codec 2 ------------------------------------------------------------------------------
class Codec2:
    NAMES = ['libcodec2.so.1.2', 'libcodec2.so.1.1', 'libcodec2.so.1.0', 'libcodec2.so.0.9', 'libcodec2.so',
             'libcodec2.dylib', '/opt/homebrew/lib/libcodec2.dylib', '/usr/local/lib/libcodec2.dylib', 'libcodec2.dll']

    def __init__(self):
        self.lib = None
        env = os.environ.get('KRAKEN_CODEC2_LIB', '')
        if env.lower() in ('none', 'off'):
            return
        for n in ([env] if env else []) + self.NAMES:
            try:
                self.lib = ctypes.CDLL(n)
                self.name = n
                break
            except OSError:
                continue
        if self.lib:
            self.lib.codec2_create.restype = ctypes.c_void_p
            self.lib.codec2_create.argtypes = [ctypes.c_int]
            self.lib.codec2_encode.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_void_p]
            self.lib.codec2_destroy.argtypes = [ctypes.c_void_p]

    def encoder(self, rate):
        if not self.lib:
            return None
        st = self.lib.codec2_create(0 if rate == 3200 else 2)
        n = 160 if rate == 3200 else 320

        def enc(pcm):
            a = np.ascontiguousarray(np.clip(np.round(pcm * 32767), -32768, 32767).astype(np.int16))
            out = ctypes.create_string_buffer(8)
            self.lib.codec2_encode(st, out, a.ctypes.data)
            return out.raw
        return enc, n


def synth_voice(seconds, rng):
    # a voice-like test signal at 8 kHz: a glottal pulse train with a moving
    # pitch through three vowel formants, syllables at ~4 Hz
    from scipy.signal import lfilter
    fs = 8000
    n = int(seconds * fs) + 640
    t = np.arange(n) / fs
    f0 = 120 + 30 * np.sin(2 * np.pi * 0.7 * t) + 10 * np.sin(2 * np.pi * 2.3 * t)
    ph = np.cumsum(f0 / fs)
    src = (np.diff(np.floor(ph), prepend=0) > 0).astype(float)
    vowels = [(730, 1090, 2440), (270, 2290, 3010), (300, 870, 2240), (530, 1840, 2480), (570, 840, 2410)]
    out = np.zeros(n)
    syl = int(0.25 * fs)
    for k in range(0, n, syl):
        f = vowels[rng.integers(len(vowels))]
        seg = src[k:k + syl].copy()
        for fc in f:
            r = np.exp(-np.pi * 90 / fs)
            a = [1, -2 * r * np.cos(2 * np.pi * fc / fs), r * r]
            seg = lfilter([1 - r], a, seg)
        env = np.sin(np.pi * np.arange(len(seg)) / syl) ** 0.5
        out[k:k + len(seg)] = seg * env
    return 0.5 * out / (np.max(np.abs(out)) + 1e-12)


def read_wav_8k(path):
    import wave
    from fractions import Fraction
    from scipy.signal import resample_poly
    with wave.open(path) as w:
        if w.getsampwidth() != 2:
            raise SystemExit('--audio: 16-bit WAV only')
        x = np.frombuffer(w.readframes(w.getnframes()), np.int16).astype(float) / 32768.0
        x = x.reshape(-1, w.getnchannels())[:, 0]
        fr = Fraction(8000, w.getframerate())
        if fr != 1:
            x = resample_poly(x, fr.numerator, fr.denominator)
    return x


# --- transmissions --------------------------------------------------------------------------
def transmission(c, rng, c2):
    syms, log = [], []

    def emit(kind, s, **info):
        info.update(kind=kind, sym=len(syms))
        log.append(info)
        syms.extend(s)

    mode = c['mode']
    if mode == 'bert':
        syms.extend(preamble(bert=True))
        p = 1   # PRBS9 x^9 + x^5 + 1, state 1: the generated bit is the output
        nf = max(1, int(round(c['dur'] / 0.04)))
        for _ in range(nf):
            bits = []
            for _ in range(197):
                b = ((p >> 8) ^ (p >> 4)) & 1
                p = ((p << 1) | b) & 0x1FF
                bits.append(b)
            emit('bert', frame('bert', conv(bits, P2, keep=368)))
        if c['eot']:
            syms.extend(eot())
        return syms, log

    # META: the AES nonce, text blocks, GNSS or extended callsigns, else zero
    metas, meta_kind = [bytes(14)], 'none'
    if c['enc'].startswith('aes'):
        metas, meta_kind = [bytes(rng.integers(0, 256, 14, dtype=np.uint8))], 'iv'
    elif c['gps']:
        metas, meta_kind = [gnss_meta(c['gps'], c['station'])], 'gnss'
    elif c['orig'] or c['refl']:
        metas, meta_kind = [addr6(c['orig'] or ' ') + addr6(c['refl'] or ' ') + bytes(2)], 'ecd'
    elif c['text']:
        metas, meta_kind = text_blocks(c['text'], c['v3']), 'text'
    if c['enc'] != 'none' and meta_kind != 'iv':
        meta_kind = 'none'
        metas = [bytes(14)]
    lsds = [lsd(c, meta_kind, m) for m in metas]

    if mode == 'packet':
        if c['sms']:
            body = bytes([0x05]) + c['sms'].encode('utf-8') + b'\0'
        else:
            body = bytes([0x00]) + (c['data'] or 'TEST').encode('utf-8')
        body += crc16(body).to_bytes(2, 'big')
        syms.extend(preamble())
        emit('lsf', lsf_frame(lsds[0]))
        n = (len(body) + 24) // 25
        for i in range(n):
            chunk = body[25 * i:25 * i + 25]
            last = i == n - 1
            emit('packet', packet_frame(chunk + bytes(25 - len(chunk)), last, len(chunk) if last else i),
                 counter=len(chunk) if last else i, eof=last)
        if c['eot']:
            syms.extend(eot())
        return syms, log

    rate = 1600 if mode == 'voice1600' else 3200
    nf = max(1, int(round(c['dur'] / 0.04)))
    enc = c2.encoder(rate) if mode in ('voice', 'voice1600') else None
    speech = None
    if enc:
        speech = read_wav_8k(c['audio']) if c['audio'] else synth_voice(nf * 0.04, rng)
        if len(speech) < nf * 320:
            speech = np.tile(speech, nf * 320 // len(speech) + 1)
    data = (c['data'] or ('M17 data from ' + c['src'] + '. ')).encode('utf-8')
    dpos = 0
    if c['late'] == 0:
        syms.extend(preamble())
        emit('lsf', lsf_frame(lsds[0]))
    frames = []   # (fn, payload, c2 frames)
    for k in range(nf):
        c2f = []
        if mode in ('voice', 'voice1600'):
            if c['enc'] != 'none':
                pay = bytes(rng.integers(0, 256, 16, dtype=np.uint8))
            elif enc:
                f, n = enc
                if rate == 3200:
                    c2f = [f(speech[320 * k:320 * k + 160]), f(speech[320 * k + 160:320 * k + 320])]
                    pay = c2f[0] + c2f[1]
                else:
                    c2f = [f(speech[320 * k:320 * k + 320])]
                    d8 = bytes(data[(dpos + i) % len(data)] for i in range(8))
                    dpos += 8
                    pay = c2f[0] + d8
            else:
                pay = bytes(rng.integers(0, 256, 16, dtype=np.uint8))
                if rate == 1600:
                    pay = pay[:8] + bytes(data[(dpos + i) % len(data)] for i in range(8))
                    dpos += 8
        else:
            pay = bytes(data[(dpos + i) % len(data)] for i in range(16)) if c['enc'] == 'none' \
                else bytes(rng.integers(0, 256, 16, dtype=np.uint8))
            dpos += 16
        frames.append((k, pay, c2f))
    if c['signed']:
        ts = 220000000   # 2026-12-21 (seconds since 2020-01-01)
        frames.append((0x7FFB, addr6(c['src']) + addr6(c['dst']) + ts.to_bytes(4, 'big'), []))
        sig = bytes(rng.integers(0, 256, 64, dtype=np.uint8))
        for i, fn in enumerate((0x7FFC, 0x7FFD, 0x7FFE, 0xFFFF)):
            frames.append((fn, sig[16 * i:16 * i + 16], []))
    elif c.get('eos', 1):
        fn, pay, c2f = frames[-1]
        frames[-1] = (fn | 0x8000, pay, c2f)
    for i, (fn, pay, c2f) in enumerate(frames):
        if i < c['late']:
            continue
        cnt = i % 6
        cur = lsds[(i // 6) % len(lsds)]
        emit('stream', stream_frame(cur, cnt, fn, pay), fn=fn, lich=cnt, c2=[x.hex() for x in c2f])
    if c['eot']:
        syms.extend(eot())
    return syms, log


def rrc(sps, span, alpha):
    t = np.arange(-span * sps, span * sps + 1) / sps
    h = np.zeros(len(t))
    for i, x in enumerate(t):
        if abs(x) < 1e-9:
            h[i] = 1 - alpha + 4 * alpha / np.pi
        elif abs(abs(4 * alpha * x) - 1) < 1e-9:
            h[i] = alpha / np.sqrt(2) * ((1 + 2 / np.pi) * np.sin(np.pi / (4 * alpha)) + (1 - 2 / np.pi) * np.cos(np.pi / (4 * alpha)))
        else:
            h[i] = (np.sin(np.pi * x * (1 - alpha)) + 4 * alpha * x * np.cos(np.pi * x * (1 + alpha))) / (np.pi * x * (1 - (4 * alpha * x) ** 2))
    return h


def modulate(syms, rate):
    # symbols -> RRC 0.5 (span +-8 symbols), unit gain per symbol -> FM
    up = np.zeros((len(syms) + 2 * PAD) * SPS)
    up[PAD * SPS:(PAD + len(syms)) * SPS:SPS] = syms
    h = rrc(SPS, 8, 0.5)
    f = np.convolve(up, h * SPS / h.sum(), 'same') * DEV
    x = np.exp(2j * np.pi * np.cumsum(f) / RATE)
    if abs(rate - RATE) > 1e-6:
        from fractions import Fraction
        from scipy.signal import resample_poly
        fr = Fraction(rate / RATE).limit_denominator(1000)
        x = resample_poly(x, fr.numerator, fr.denominator)
    return x


KEYS = {'dur': float, 'src': str, 'dst': str, 'mode': str, 'can': int, 'enc': str, 'text': str, 'gps': str,
        'station': int, 'orig': str, 'refl': str, 'late': int, 'signed': int, 'v3': int, 'sms': str, 'data': str,
        'audio': str, 'eot': int, 'eos': int}


def main():
    a = sys.argv[1:]
    if not a or a[0].startswith('-') or len(a) % 2 == 0:
        print(__doc__)
        sys.exit(2)
    out = a[0]
    rate, seed = RATE, 7
    defaults = {'dur': 3.0, 'src': 'N0CALL', 'dst': 'BROADCAST', 'mode': 'voice', 'can': 0, 'enc': 'none',
                'text': '', 'gps': '', 'station': 1, 'orig': '', 'refl': '', 'late': 0, 'signed': 0, 'v3': 0,
                'sms': '', 'data': '', 'audio': '', 'eot': 1, 'eos': 1}
    txs, cur = [], defaults
    for i in range(1, len(a), 2):
        k, v = a[i].lstrip('-'), a[i + 1]
        if k == 'rate':
            rate = float(v)
        elif k == 'seed':
            seed = int(v)
        elif k == 'at':
            cur = dict(defaults, at=float(v))
            txs.append(cur)
        elif k in KEYS:
            cur[k] = KEYS[k](v)
        else:
            raise SystemExit('unknown option --' + k)
    for c in txs:
        if c['mode'] not in ('voice', 'voice1600', 'data', 'packet', 'bert') or c['enc'] not in ENC \
                or not 0 <= c['can'] <= 15 or (c['v3'] and c['mode'] == 'voice1600'):
            raise SystemExit('bad options: %r' % c)
        for k in ('src', 'dst', 'orig', 'refl'):
            if c[k] and c[k].upper() != 'BROADCAST' and (len(c[k]) > 9 or any(ch not in ALPHABET for ch in c[k].upper())):
                raise SystemExit('bad callsign --%s %s' % (k, c[k]))
    if not txs:
        raise SystemExit('no transmission (--at T ...)')
    rng = np.random.default_rng(seed)
    c2 = Codec2()
    parts, calls = [], []
    for c in txs:
        syms, log = transmission(c, rng, c2)
        y = modulate(syms, rate)
        parts.append((c, y))
        for f in log:   # the first sync symbol's centre, s from the file start
            f['t'] = round(c['at'] + (PAD + f.pop('sym')) / 4800.0, 6)
        calls.append(dict(c, end=round(c['at'] + len(y) / rate, 6), frames=log))
        print('%8.3f .. %8.3f s  %-9s -> %-9s  %-9s %-6s %3d frames%s' % (
            c['at'], c['at'] + len(y) / rate, c['src'], c['dst'], c['mode'], c['enc'], len(log),
            '' if c['mode'] not in ('voice', 'voice1600') or c['enc'] != 'none' else
            ('  Codec 2: ' + c2.name if c2.lib else '  Codec 2 not found: random voice bits')))
    end = max(c['at'] + len(y) / rate for c, y in parts) + 0.3
    x = np.zeros(int(end * rate), np.complex128)
    for c, y in parts:
        n0 = int(round(c['at'] * rate))
        x[n0:n0 + len(y)] += y
    x.astype(np.complex64).tofile(out)
    with open(out.rsplit('.', 1)[0] + '.json', 'w') as fh:
        json.dump({'rate': rate, 'seed': seed, 'codec2': c2.name if c2.lib else '', 'transmissions': calls}, fh, indent=1)


if __name__ == '__main__':
    main()
