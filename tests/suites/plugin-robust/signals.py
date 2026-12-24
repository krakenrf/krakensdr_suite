"""Loads the test transmissions make_testsignal.py builds, brings them to what
the plugin gets live (its own rate, its VFO's centre), and damages them."""
import json
import math

import numpy as np
from scipy import signal as ss

MAXCH = 5


def load(path, plugin, seconds=None, start=0.0, channels=None, snr_db=25.0, seed=1):
    """path = CACHE/ID (without extension) -> (x[antenna, sample] complex64, rate, sidecar)."""
    with open(path + '.json') as f:
        sc = json.load(f)
    ch, fr = int(sc['channels']), float(sc['rate'])
    want = channels or (min(ch, MAXCH) if plugin.get('array') or plugin.get('multichannel') else 1)
    rate = float(plugin.get('sample_rate') or 0)
    if not rate:
        rate = min(fr, sc.get('vfo_bw_khz', fr / 1e3) * 1e3) if sc['format'] == 'cu8' else fr
    n0 = int(start * fr)
    n1 = int(sc['samples']) if seconds is None else min(int(sc['samples']), n0 + int(seconds * fr))
    if sc['format'] == 'cu8':
        raw = np.memmap(path + '.dat', np.uint8, 'r')[2 * ch * n0:2 * ch * n1].reshape(-1, ch, 2)
        x = ((raw[:, :want, 0].astype(np.float32) - 127.5) + 1j * (raw[:, :want, 1].astype(np.float32) - 127.5)) / 127.5
        x = x.T.astype(np.complex64)
        off = float(sc.get('band_offset_hz', 0))
        if off and rate < fr:
            x = x * np.exp(-2j * np.pi * off / fr * np.arange(x.shape[1])).astype(np.complex64)
    else:
        raw = np.memmap(path + '.dat', np.complex64, 'r')[ch * n0:ch * n1].reshape(-1, ch)
        x = np.array(raw[:, :want].T)
        p = float(np.mean(np.abs(x) ** 2)) or 1.0
        x = x * (0.1 / math.sqrt(p))
        rng = np.random.default_rng(seed)
        s = 0.1 * 10 ** (-snr_db / 20) / math.sqrt(2)
        x = x + (rng.normal(0, s, x.shape) + 1j * rng.normal(0, s, x.shape))
    if rate != fr:
        g = math.gcd(int(round(rate)), int(round(fr)))
        up, dn = int(round(rate)) // g, int(round(fr)) // g
        x = ss.resample_poly(x, up, dn, axis=1)
    return np.ascontiguousarray(x.astype(np.complex64)), rate, sc


def options(sc, plugin_id):
    """The catalogue's own options of this plugin: DIGITAL_OPT:0:<id>.<key>:<value>."""
    out = []
    for c in sc.get('commands', '').replace('\r', '').split('\n'):
        p = c.split(':', 3)
        if len(p) == 4 and p[0] == 'DIGITAL_OPT' and p[2].startswith(plugin_id + '.'):
            out.append((p[2].split('.', 1)[1], p[3]))
    return out


def noise(rng, m, n, rms=0.1):
    return (rng.normal(0, rms / 1.4142, (m, n)) + 1j * rng.normal(0, rms / 1.4142, (m, n))).astype(np.complex64)


def rms(x):
    return float(np.sqrt(np.mean(np.abs(x) ** 2))) or 1e-3


# ---- damage: each takes (rng, x, rate) and returns the samples to feed -------
def d_clean(r, x, fs):
    return x


def d_dropouts(r, x, fs):
    """Short holes (0.05 - 3 ms) every ~40 ms: a few symbols wrong in every frame."""
    x = x.copy()
    n = x.shape[1]
    for _ in range(max(1, int(n / fs * 25))):
        k, w = int(r.integers(n)), max(1, int(fs * 10 ** r.uniform(-4.3, -2.5)))
        x[:, k:k + w] *= float(r.choice([0, 0, -1, 0.05]))
    return x


def d_bursts(r, x, fs):
    """Noise bursts 0 - 15 dB over the signal."""
    x = x.copy()
    n, a = x.shape[1], rms(x)
    for _ in range(max(1, int(n / fs * 12))):
        k, w = int(r.integers(n)), max(1, int(fs * 10 ** r.uniform(-4, -1.9)))
        w = min(w, n - k)
        x[:, k:k + w] += noise(r, x.shape[0], w, a * 10 ** (r.uniform(0, 15) / 20))
    return x


def d_weak(r, x, fs):
    """The level fades to nothing and back: noise 2 dB over to 14 dB under the signal."""
    n = x.shape[1]
    f = np.interp(np.arange(n), np.linspace(0, n, 13), r.uniform(-2, 14, 13))
    a = rms(x)
    return x + (noise(r, x.shape[0], n, a) * (10 ** (-f / 20)).astype(np.float32)).astype(np.complex64)


def d_jumps(r, x, fs):
    """Phase and frequency steps, timing slips (samples dropped or doubled)."""
    n = x.shape[1]
    t = np.arange(n)
    ph = np.zeros(n)
    for _ in range(max(2, int(n / fs * 4))):
        k = int(r.integers(n))
        ph[k:] += r.uniform(-np.pi, np.pi) + 2 * np.pi * r.uniform(-1, 1) * min(400, fs / 100) / fs * (t[k:] - k)
    y = x * np.exp(1j * ph).astype(np.complex64)
    parts, i = [], 0
    for k in sorted(int(v) for v in r.integers(0, n, 8)):
        parts.append(y[:, i:k])
        i = min(n, k + int(r.integers(0, max(2, fs / 2000)))) if r.random() < 0.5 else max(0, k - int(r.integers(0, max(2, fs / 2000))))
    parts.append(y[:, i:])
    return np.concatenate(parts, axis=1)


def d_cut(r, x, fs):
    """Bursts cut off anywhere, the next one starting at once."""
    n = x.shape[1]
    out = []
    for _ in range(12):
        k = int(r.integers(n))
        out.append(x[:, k:k + int(r.uniform(0.02, 0.3) * n)])
    y = np.concatenate(out, axis=1)
    return y[:, :int(1.2 * n)]


def d_overlay(r, x, fs):
    """The signal over itself: another time, another carrier, near the same level."""
    n = x.shape[1]
    k = int(r.integers(n // 8, max(n // 8 + 1, n - n // 8)))
    s = np.roll(x, k, axis=1) * np.exp(2j * np.pi * r.uniform(-1, 1) * fs / 60 / fs * np.arange(n)).astype(np.complex64)
    return x + s * np.float32(10 ** (r.uniform(-9, 0) / 20))


def d_skew(r, x, fs):
    """Antennas shifted against each other in time (a set that lost samples)."""
    y = np.stack([np.roll(c, int(r.integers(-200, 200))) for c in x])
    if x.shape[0] > 2:
        y[1] = 0
        y[2] = y[0]
    return y


def d_rate(r, x, fs):
    """A clock 3 % off, and one far off."""
    n = x.shape[1]
    a, b = x[:, :n // 2], x[:, n // 2:]
    return np.concatenate([ss.resample_poly(a, 100, 103, axis=1), ss.resample_poly(b, 5, 4, axis=1)], axis=1).astype(np.complex64)


def d_levels(r, x, fs):
    """Clipped at full scale, all zero, stuck at a constant, far too loud and far too small."""
    n = x.shape[1]
    w = n // 6
    p = rms(x)
    a = np.clip(np.ascontiguousarray(x[:, :w] * 30 / p).view(np.float32), -1, 1).view(np.complex64)
    c = np.full((x.shape[0], w), 1 + 1j, np.complex64)
    return np.concatenate([a, np.zeros((x.shape[0], w), np.complex64), x[:, w:2 * w], c, x[:, 2 * w:3 * w] * 1e6,
                           x[:, 3 * w:4 * w], x[:, 4 * w:5 * w] * 1e-12, x[:, 5 * w:]], axis=1)


def d_flips(r, x, fs):
    """Single symbols turned round: phase inverted / conjugated for 0.1 - 1 ms, ~120 times a second."""
    x = x.copy()
    n = x.shape[1]
    for _ in range(max(1, int(n / fs * 120))):
        k, w = int(r.integers(n)), max(1, int(fs * 10 ** r.uniform(-4.5, -3)))
        s = x[:, k:k + w]
        x[:, k:k + w] = np.conj(s) if r.random() < 0.5 else -s
    return x


DAMAGE = {k[2:]: v for k, v in globals().items() if k.startswith('d_')}
