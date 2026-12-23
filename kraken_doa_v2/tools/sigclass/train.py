#!/usr/bin/env python3
"""Signal classifier training: synthetic captures -> the C++ core's features
-> labelled examples -> one MLP per view -> sigclass.model + a report.

  train.py gen --name A --count N --seed S [--jobs 10] [--work DIR]
        scenes.py captures (2.4 MHz cu8 + truth), each batch run through
        `sigclass_tool features` and matched to the truth (ingest, beside the
        composer) -> WORK/ds/A/batch_NNNNN.npz; the captures are deleted
  train.py build --name A [--name B ...] --out WORK/ds/X.npz
        the batches merged into one cache (retraining needs no regeneration)
  train.py fit --data WORK/ds/A.npz [--test WORK/ds/B.npz] [--hidden 192,96]
        [--epochs 40] [--model OUT] [--report OUT.txt] [--seed 1] [--limit N]
        per view: train / val / test split by bank clip (disjoint payloads,
        IDs, modes), class-weighted cross-entropy (label smoothing), Adam with
        decoupled weight decay, dropout; temperature per view fitted on val;
        min_confidence where the shown predictions are >= 95 % precise on val
  train.py gradcheck                      the MLP's gradient against finite differences
  train.py ingest BATCH --ds DIR          one batch (what gen runs per batch)

Matching (a detection's band [offset -+ bw/2] against each truth's 99 %
band, at least its SNR bandwidth wide; truths not on air in the capture are
ignored): cover_d = overlap / detection width, cover_t = overlap / truth width.
A truth is a candidate when cover_d >= 0.5 or cover_t >= 0.5; with several
candidates of one class (co-channel transmitters of one system) that class,
else the one with >= 6 dB more in-detection power (SNR x bandwidth x cover_t
x on_air) than all the others together labels it, else the detection is
dropped (ambiguous). No truth with cover_d or cover_t over 0.1: the
detection is labelled `none` (noise, leakage, images); in between: dropped.
A truth on air for >= 10 % of the capture and >= 50 % inside the band is
"detected" when a detection was labelled with it or covers >= 30 % of it
(the detection ceiling in the report).

numpy + scipy only (the trainer is written here; no torch / sklearn).
"""
import os

for _v in ('OPENBLAS_NUM_THREADS', 'OMP_NUM_THREADS', 'MKL_NUM_THREADS'):
    os.environ.setdefault(_v, '8')

import argparse  # noqa: E402
import datetime  # noqa: E402
import glob  # noqa: E402
import json  # noqa: E402
import shlex  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import time  # noqa: E402
import zlib  # noqa: E402

import numpy as np  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from bank import default_work, load_classes  # noqa: E402
import model_io  # noqa: E402

REPO = os.path.normpath(os.path.join(HERE, '..', '..'))
TOOL = os.path.join(REPO, 'tools', 'build', 'sigclass_tool')
NUM_VIEWS = 4
VIEW_NAME = ['24 kHz', '96 kHz', '480 kHz', '2.4 MHz']
DET_KEYS = ['offset_hz', 'bw_hz', 'snr_db', 'peak_db', 'duty', 'bursty', 'fills_band', 'view']


def label_ids():
    return [c['id'] for c in load_classes()]


# ------------------------------------------------------------------ ingest

def truth_band(s):
    lo, hi = float(s['lo_hz']), float(s['hi_hz'])
    mid = 0.5 * (lo + hi)
    half = 0.5 * max(hi - lo, float(s.get('bw_hz') or 0.0), 200.0)
    return mid - half, mid + half


STRONG_SNR_DB, STRONG_BELOW_DB, STRONG_REACH_HZ = 20.0, 15.0, 25e3


def near_strong(a, b, det_snr, lo, hi, t_snr):
    """a detection [a, b] outside a strong truth's band [lo, hi] (SNR >= 20 dB), within
    max(2 x its width, 25 kHz) of it and >= 15 dB weaker: its skirt / sidelobe / an
    8-bit product of it (called with the mirrored band: its IQ image)"""
    gap = max(lo - b, a - hi)
    return t_snr >= STRONG_SNR_DB and gap < max(2.0 * (hi - lo), STRONG_REACH_HZ) and det_snr <= t_snr - STRONG_BELOW_DB


def match_capture(dets, truth, lab):
    """dets: list of dicts (tool rows of one capture); truth: the capture's
    truth line -> per detection (label, truth index, cover_d, cover_t) and
    per truth (detected?, the view of the detection that matched)"""
    sig = [s for s in truth['signals']]
    live = [i for i, s in enumerate(sig) if s['on_air'] > 0 and (s['in_band'] is None or s['in_band'] > 0)]
    bands = {i: truth_band(sig[i]) for i in live}
    out = []
    t_det = {i: -1 for i in range(len(sig))}
    t_cov = {i: 0.0 for i in range(len(sig))}
    t_amb = {i: False for i in range(len(sig))}
    for d in dets:
        a = d['offset_hz'] - 0.5 * max(d['bw_hz'], 100.0)
        b = d['offset_hz'] + 0.5 * max(d['bw_hz'], 100.0)
        cands, mx = [], 0.0
        covs = {}
        for i in live:
            lo, hi = bands[i]
            ov = max(0.0, min(b, hi) - max(a, lo))
            cd, ct = ov / (b - a), ov / (hi - lo)
            covs[i] = (cd, ct)
            mx = max(mx, cd, ct)
            # near a wide or pulsed signal (its spectrum spreads past its 99 % band:
            # skirts, lobes, pilots at the edge) a detection is not clearly 'none'
            wt = hi - lo
            if wt > 100e3 and ov == 0.0 and min(abs(a - hi), abs(b - lo)) < 0.5 * wt:
                mx = max(mx, 0.2)
            # ... or near a strong one (its skirt, sidelobes, 8-bit products: they carry
            # its modulation - not clearly 'none' either)
            if ov == 0.0 and (near_strong(a, b, d['snr_db'], lo, hi, sig[i]['snr_db']) or
                              near_strong(a, b, d['snr_db'], -hi, -lo, sig[i]['snr_db'])):     # (or its IQ image)
                mx = max(mx, 0.2)
            if ct > t_cov[i]:
                t_cov[i] = ct
                if ct >= 0.3 and t_det[i] < 0:
                    t_det[i] = d['view']
            if cd >= 0.5 or ct >= 0.5:
                s = sig[i]
                p = 10 ** (s['snr_db'] / 10) * s['bw_hz'] * min(ct, 1.0) * s['on_air']
                cands.append((p, i))
        if cands:
            cands.sort(reverse=True)
            same = len({sig[i]['class'] for _, i in cands}) == 1     # co-channel radios of one system
            if len(cands) == 1 or same or cands[0][0] >= 4.0 * sum(p for p, _ in cands[1:]):
                i = cands[0][1]
                out.append((lab.index(sig[i]['class']), i, covs[i][0], covs[i][1]))
                t_det[i] = d['view']
                continue
            for _, i in cands:
                t_amb[i] = True
            out.append((-1, -1, 0.0, 0.0))
        elif mx < 0.1:
            out.append((lab.index('none'), -1, 0.0, 0.0))
        else:
            out.append((-1, -1, 0.0, 0.0))
    match_capture.extra = (t_cov, t_amb)
    return out, t_det


def ingest(batch, ds):
    lab = label_ids()
    os.makedirs(ds, exist_ok=True)
    name = os.path.basename(os.path.normpath(batch))
    dst = os.path.join(ds, name + '.npz')
    if os.path.exists(dst):
        return
    truths = [json.loads(l) for l in open(os.path.join(batch, 'truth.jsonl'))]
    lst = os.path.join(batch, 'files.txt')
    with open(lst, 'w') as fh:
        for t in truths:
            fh.write(os.path.join(batch, t['file']) + '\n')
    pre = os.path.join(batch, 'feat')
    r = subprocess.run([TOOL, 'features', '--rate', '2400000', '--format', 'cu8', '--out', pre, '--list', lst],
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit('sigclass_tool features failed: ' + r.stderr[-2000:])
    lay = json.loads(subprocess.run([TOOL, 'layout'], capture_output=True, text=True).stdout)
    D = int(lay['dim'])
    X = np.fromfile(pre + '.f32', np.float32).reshape(-1, D)
    # the symbol sequence (layout v3, the last group) apart and as int8 (x 127): the
    # caches would be 3x larger in float32
    sq = [g for g in lay['groups'] if g['name'] == 'symseq']
    Q = None
    if sq:
        o0, n0 = int(sq[0]['offset']), int(sq[0]['length'])
        Q = np.rint(np.clip(np.nan_to_num(X[:, o0:o0 + n0]), -1, 1) * 127).astype(np.int8)
        X = np.ascontiguousarray(np.delete(X, np.s_[o0:o0 + n0], axis=1))
    rows = [json.loads(l) for l in open(pre + '.jsonl')]
    by = {}
    for k, rw in enumerate(rows):
        by.setdefault(os.path.basename(rw['file']), []).append(k)
    n = len(rows)
    y = np.full(n, -1, np.int16)
    tidx = np.full(n, -1, np.int16)
    cov = np.zeros((n, 2), np.float32)
    cap = np.zeros(n, np.int64)
    clip = np.array([''] * n, dtype=object)
    tsnr = np.full(n, np.nan, np.float32)
    ton = np.full(n, np.nan, np.float32)
    T = {k: [] for k in ('cap', 'cls', 'clip', 'snr', 'on_air', 'in_band', 'bw', 'det_view', 'spur', 'lo', 'hi', 'maxcov', 'amb')}
    for t in truths:
        ks = by.get(t['file'], [])
        res, t_det = match_capture([rows[k] for k in ks], t, lab)
        t_cov, t_amb = match_capture.extra
        for k, (lb, ti, cd, ct) in zip(ks, res):
            y[k], tidx[k], cov[k] = lb, ti, (cd, ct)
            cap[k] = t['index']
            if ti >= 0:
                s = t['signals'][ti]
                clip[k] = s['clip'] or ('spur-%d' % t['index'])
                tsnr[k], ton[k] = s['snr_db'], s['on_air']
            else:
                clip[k] = 'cap-%d' % t['index']
        for i, s in enumerate(t['signals']):
            T['cap'].append(t['index'])
            T['cls'].append(lab.index(s['class']))
            T['clip'].append(s['clip'] or ('spur-%d' % t['index']))
            T['snr'].append(s['snr_db'])
            T['on_air'].append(s['on_air'])
            T['in_band'].append(-1.0 if s['in_band'] is None else s['in_band'])
            T['bw'].append(s['bw_hz'])
            T['det_view'].append(t_det[i])
            T['spur'].append(bool(s['spur']))
            lo, hi = truth_band(s)
            T['lo'].append(lo)
            T['hi'].append(hi)
            T['maxcov'].append(t_cov[i])
            T['amb'].append(t_amb[i])
    for t in truths:
        if t['file'] not in by:
            pass
    det = np.array([[rw[k] for k in DET_KEYS] for rw in rows], np.float64).reshape(-1, len(DET_KEYS))
    extra = {'Q': Q} if Q is not None else {}
    np.savez(dst + '.tmp.npz', X=X, y=y, tidx=tidx, cov=cov, cap=cap, clip=clip.astype(str), tsnr=tsnr, ton=ton, det=det,
             **extra, **{'T_' + k: np.array(v) for k, v in T.items()})
    os.replace(dst + '.tmp.npz', dst)
    for f in (pre + '.f32', pre + '.jsonl', lst):
        os.remove(f)


def cmd_gen(o):
    ds = os.path.join(o.work, 'ds', o.name)
    os.makedirs(ds, exist_ok=True)
    out = os.path.join(o.shm, o.name)
    consume = ' '.join(shlex.quote(x) for x in [sys.executable, '-I', os.path.abspath(__file__), 'ingest', '{batch}', '--ds', ds])
    cmd = [sys.executable, '-I', os.path.join(HERE, 'scenes.py'), '--work', o.work, '--count', str(o.count), '--first', str(o.first),
           '--batch', str(o.batch), '--jobs', str(o.jobs), '--seed', str(o.seed), '--out', out, '--consume', consume,
           '--consumers', str(o.consumers), '--max-gb', '6']
    if o.classes:
        cmd += ['--classes', o.classes]
    # batches already ingested are skipped by scenes.py only while their folder exists: skip them here
    print(' '.join(cmd), flush=True)
    sys.exit(subprocess.run(cmd).returncode)


def cmd_build(o):
    parts = []
    for nm in o.name:
        fs = sorted(glob.glob(os.path.join(o.work, 'ds', nm, 'batch_*.npz')))
        parts += fs
        print('%s: %d batches' % (nm, len(fs)))
    acc = {}
    for f in parts:
        z = np.load(f, allow_pickle=False)
        for k in z.files:
            acc.setdefault(k, []).append(z[k])
    # keys every batch has (batches ingested by an older train.py may lack newer ones)
    out = {k: np.concatenate(v) for k, v in acc.items() if len(v) == len(parts)}
    np.savez(o.out, **out)
    print('%s: %d detections, %d truths' % (o.out, len(out['y']), len(out['T_cls'])))


# ------------------------------------------------------------------ the MLP

class MLP:
    def __init__(self, sizes, rng):
        self.W, self.b = [], []
        for i in range(len(sizes) - 1):
            fan = sizes[i]
            self.W.append((rng.standard_normal((sizes[i + 1], fan)) * np.sqrt(2.0 / fan)).astype(np.float32))
            self.b.append(np.zeros(sizes[i + 1], np.float32))

    def params(self):
        return self.W + self.b

    def forward(self, X, drop=0.0, rng=None):
        dt = X.dtype
        acts, masks = [X], []
        a = X
        for i in range(len(self.W)):
            z = a @ self.W[i].T + self.b[i]
            if i + 1 < len(self.W):
                a = np.maximum(z, 0)
                if drop > 0:
                    scale = np.asarray(1.0 / (1.0 - drop), dtype=dt)
                    m = (rng.random(a.shape, dtype=np.float32) >= np.float32(drop)).astype(dt) * scale
                    a = a * m
                else:
                    m = None
                masks.append(m)
                acts.append(a)
            else:
                a = z
        return a, acts, masks

    def loss_grad(self, X, Y, w, drop=0.0, rng=None, w_norm=None, kd_Y=None, kd_alpha=0.0, kd_T=2.0):
        """Y: target distributions (n, C); w: sample weights (n,) -> loss, grads"""
        dt = X.dtype
        logits, acts, masks = self.forward(X, drop, rng)
        z = logits - logits.max(axis=1, keepdims=True)
        ez = np.exp(z)
        se = ez.sum(axis=1, keepdims=True)
        logp = z - np.log(se)
        p = ez / se
        ws = (w / (w_norm if w_norm is not None else w.sum())).astype(dt, copy=False)
        loss = -float(np.sum(ws[:, None] * Y * logp))
        g = (p - Y) * ws[:, None]
        if kd_Y is not None and kd_alpha > 0.0:
            inv_T = np.asarray(1.0 / kd_T, dtype=dt)
            zt = logits * inv_T
            zt = zt - zt.max(axis=1, keepdims=True)
            pt = np.exp(zt)
            pt /= pt.sum(axis=1, keepdims=True)
            a_kd = np.asarray(kd_alpha, dtype=dt)
            g = (np.asarray(1.0, dtype=dt) - a_kd) * g + (a_kd * np.asarray(kd_T, dtype=dt)) * (pt - kd_Y) * ws[:, None]
        gW, gb = [None] * len(self.W), [None] * len(self.W)
        for i in range(len(self.W) - 1, -1, -1):
            gW[i] = g.T @ acts[i]
            gb[i] = g.sum(axis=0)
            if i > 0:
                g = g @ self.W[i]
                g = g * (acts[i] > 0)
                if masks[i - 1] is not None:
                    g = g * masks[i - 1]
        return loss, gW + gb

    def logits(self, X, bs=8192):
        return np.concatenate([self.forward(X[i:i + bs])[0] for i in range(0, len(X), bs)]) if len(X) else np.zeros((0, len(self.b[-1])))


class ConvMLP(MLP):
    """the symbol-sequence front end + the MLP: Conv1D (C in, K filters, L taps) over
    the sequence Q (n, C, S), ReLU, max and mean over time -> appended to the other
    features -> the MLP (im2col + GEMM; model_io's / model.cpp's format 2)"""

    def __init__(self, sizes, rng, K, C, L):
        super().__init__(sizes, rng)
        self.K, self.C, self.L = K, C, L
        self.Wc = (rng.standard_normal((K, C * L)) * np.sqrt(2.0 / (C * L))).astype(np.float32)
        self.bc = np.zeros(K, np.float32)

    def params(self):
        return self.W + self.b + [self.Wc, self.bc]

    def cols(self, Q):
        Q = np.ascontiguousarray(Q)
        B, C, S = Q.shape
        T = S - self.L + 1
        st = Q.strides
        v = np.lib.stride_tricks.as_strided(Q, (B, T, C, self.L), (st[0], st[2], st[1], st[2]))
        return v.reshape(B * T, C * self.L), T

    def front(self, Q):
        B = Q.shape[0]
        cols, T = self.cols(Q)
        Y = np.maximum(cols @ self.Wc.T + self.bc, 0).reshape(B, T, self.K)
        im = Y.argmax(axis=1)
        mx = np.take_along_axis(Y, im[:, None, :], axis=1)[:, 0, :]
        return np.concatenate([mx, Y.mean(axis=1)], axis=1), (cols, Y, im, T)

    def forward_all(self, X, Q, drop=0.0, rng=None):
        pooled, cache = self.front(Q)
        A0 = np.concatenate([X, pooled.astype(X.dtype)], axis=1)
        logits, acts, masks = self.forward(A0, drop, rng)
        return logits, acts, masks, cache

    def loss_grad(self, X, Q, Y, w, drop=0.0, rng=None):
        logits, acts, masks, (cols, Yc, im, T) = self.forward_all(X, Q, drop, rng)
        z = logits - logits.max(axis=1, keepdims=True)
        lse = np.log(np.exp(z).sum(axis=1, keepdims=True))
        logp = z - lse
        ws = w / w.sum()
        loss = -float(np.sum(ws[:, None] * Y * logp))
        g = (np.exp(logp) - Y) * ws[:, None]
        gW, gb = [None] * len(self.W), [None] * len(self.W)
        for i in range(len(self.W) - 1, -1, -1):
            gW[i] = g.T @ acts[i]
            gb[i] = g.sum(axis=0)
            g = g @ self.W[i]
            if i > 0:
                g = g * (acts[i] > 0)
                if masks[i - 1] is not None:
                    g = g * masks[i - 1]
        K = self.K
        gp = g[:, X.shape[1]:]
        B = X.shape[0]
        dY = np.repeat((gp[:, K:] / T)[:, None, :], T, axis=1).astype(Yc.dtype)
        bi = np.repeat(np.arange(B), K)
        ki = np.tile(np.arange(K), B)
        np.add.at(dY, (bi, im.reshape(-1), ki), gp[:, :K].reshape(-1))
        dY *= Yc > 0
        dYf = dY.reshape(B * T, K)
        gWc = dYf.T @ cols
        gbc = dYf.sum(axis=0)
        return loss, gW + gb + [gWc.astype(self.Wc.dtype), gbc.astype(self.bc.dtype)]

    def logits2(self, X, Q, bs=2048):
        if not len(X):
            return np.zeros((0, len(self.b[-1])))
        return np.concatenate([self.forward_all(X[i:i + bs], seq_of(Q[i:i + bs]))[0] for i in range(0, len(X), bs)])


def seq_of(Qi8, C=2):
    """int8 sequence rows (n, C x S) -> float32 (n, C, S)"""
    n = Qi8.shape[0]
    return (Qi8.astype(np.float32) / 127.0).reshape(n, C, -1)


class Adam:
    def __init__(self, params, lr, wd, b1=0.9, b2=0.999, eps=1e-8):
        self.p, self.lr, self.wd, self.b1, self.b2, self.eps = params, lr, wd, b1, b2, eps
        self.m = [np.zeros_like(p) for p in params]
        self.v = [np.zeros_like(p) for p in params]
        self.t = 0

    def step(self, grads, lr, decay_mask):
        self.t += 1
        c1, c2 = 1 - self.b1 ** self.t, 1 - self.b2 ** self.t
        for p, g, m, v, dm in zip(self.p, grads, self.m, self.v, decay_mask):
            dt = p.dtype
            b1 = np.asarray(self.b1, dtype=dt)
            b2 = np.asarray(self.b2, dtype=dt)
            m *= b1
            m += (np.asarray(1.0, dtype=dt) - b1) * g
            v *= b2
            v += (np.asarray(1.0, dtype=dt) - b2) * (g * g)
            upd = (m / np.asarray(c1, dtype=dt)) / (np.sqrt(v / np.asarray(c2, dtype=dt)) + np.asarray(self.eps, dtype=dt))
            if dm:
                upd = upd + np.asarray(self.wd, dtype=dt) * p
            p -= np.asarray(lr, dtype=dt) * upd


def gradcheck_conv():
    rng = np.random.default_rng(4)
    K, C, L, S, Dx = 3, 2, 4, 12, 5
    net = ConvMLP([Dx + 2 * K, 6, 3], rng, K, C, L)
    net.W = [w.astype(np.float64) for w in net.W]
    net.b = [b.astype(np.float64) + rng.standard_normal(b.shape) * 0.1 for b in net.b]
    net.Wc = net.Wc.astype(np.float64)
    net.bc = net.bc.astype(np.float64) + 0.3
    X = rng.standard_normal((9, Dx))
    Q = rng.standard_normal((9, C, S))
    Y = np.eye(3)[rng.integers(0, 3, 9)] * 0.9 + 0.1 / 3
    w = rng.uniform(0.5, 2, 9)
    loss, grads = net.loss_grad(X, Q, Y, w)
    worst = 0.0
    for p_, g_ in zip(net.params(), grads):
        for idx in np.ndindex(p_.shape):
            old = p_[idx]
            p_[idx] = old + 1e-6
            lp, _ = net.loss_grad(X, Q, Y, w)
            p_[idx] = old - 1e-6
            lm, _ = net.loss_grad(X, Q, Y, w)
            p_[idx] = old
            num = (lp - lm) / 2e-6
            worst = max(worst, abs(num - g_[idx]) / max(1e-8, abs(num) + abs(g_[idx])))
    return worst


def cmd_gradcheck(o):
    print('conv front end: worst relative gradient error %.2e (%s)' % (gradcheck_conv(), 'OK' if gradcheck_conv() < 1e-5 else 'FAIL'))
    rng = np.random.default_rng(3)
    net = MLP([7, 5, 4, 3], rng)
    net.W = [w.astype(np.float64) for w in net.W]
    net.b = [b.astype(np.float64) + rng.standard_normal(b.shape) * 0.1 for b in net.b]
    X = rng.standard_normal((11, 7))
    Y = np.eye(3)[rng.integers(0, 3, 11)] * 0.9 + 0.1 / 3
    w = rng.uniform(0.5, 2, 11)
    loss, grads = net.loss_grad(X, Y, w)
    worst = 0.0
    for p, g in zip(net.params(), grads):
        for idx in np.ndindex(p.shape):
            old = p[idx]
            p[idx] = old + 1e-6
            lp, _ = net.loss_grad(X, Y, w)
            p[idx] = old - 1e-6
            lm, _ = net.loss_grad(X, Y, w)
            p[idx] = old
            num = (lp - lm) / 2e-6
            worst = max(worst, abs(num - g[idx]) / max(1e-8, abs(num) + abs(g[idx])))
    print('gradient check: worst relative error %.2e (%s)' % (worst, 'OK' if worst < 1e-5 else 'FAIL'))
    sys.exit(0 if worst < 1e-5 else 1)


def softmax(z, T=1.0):
    z = z / T
    z = z - z.max(axis=1, keepdims=True)
    e = np.exp(z)
    return e / e.sum(axis=1, keepdims=True)


def semantic_subgroups(layout, D):
    """feature subgroups (a, b) inside X[:, :D], splitting scalar tails out of sq/quad/sym
    so subgroup energy balancing and subgroup dropout respect feature semantics."""
    out = []
    for g in layout['groups']:
        a, n = int(g['offset']), int(g['length'])
        if a >= D or g['name'] == 'symseq':
            continue
        b = min(a + n, D)
        nm = g['name']
        if nm in ('sq', 'quad') and b - a == 40:
            out += [(a, a + 32), (a + 32, b)]
        elif nm == 'sym' and b - a == 134:
            out += [(a, a + 14), (a + 14, a + 78), (a + 78, a + 102), (a + 102, b)]
        else:
            out.append((a, b))
    return out


def compute_hgb_kd(Xtr, ytr, wtr, C, kd_T, seed, log):
    """optional training-time 3-fold out-of-fold HistGradientBoostingClassifier teacher
    producing temperature-softened probability targets for knowledge distillation into the
    fast pure-MLP student (runtime stays 100% pure C++ MLP)."""
    try:
        from sklearn.ensemble import HistGradientBoostingClassifier
    except ImportError:
        sys.exit('--kd-views requires scikit-learn (HistGradientBoostingClassifier); pass --kd-views none for numpy-only training')
    t0 = time.time()
    oof = np.zeros((len(Xtr), C), np.float32)
    folds = np.random.default_rng(seed + 42).integers(0, 3, len(Xtr))
    for f in range(3):
        tr_m = folds != f
        va_m = folds == f
        hf = HistGradientBoostingClassifier(
            max_iter=160, learning_rate=0.06, max_leaf_nodes=11, min_samples_leaf=25,
            l2_regularization=2.0, max_features=0.25, early_stopping=False, random_state=seed + 100 + f,
        )
        hf.fit(Xtr[tr_m], ytr[tr_m], sample_weight=wtr[tr_m])
        oof[va_m] = hf.predict_proba(Xtr[va_m]).astype(np.float32)
    log('    3-fold OOF HGB teacher fitted in %.1f s' % (time.time() - t0))
    lz = np.log(np.maximum(oof, 1e-6)) / kd_T
    lz -= lz.max(axis=1, keepdims=True)
    p = np.exp(lz)
    return (p / p.sum(axis=1, keepdims=True)).astype(np.float32)


def fit_logit_bias(logits, y, T, reg=0.05):
    """L2-regularised per-class logit bias on val (corrects prior shift from class weighting;
    folded into the final linear layer bias with zero runtime / C++ format changes)."""
    if not len(y):
        return np.zeros(logits.shape[1], np.float32)
    C = logits.shape[1]
    z0 = logits / T
    bias = np.zeros(C, np.float64)
    tgt = np.bincount(y, minlength=C) / len(y)
    for _ in range(100):
        z = z0 + bias
        z -= z.max(axis=1, keepdims=True)
        p = np.exp(z)
        p /= p.sum(axis=1, keepdims=True)
        bias -= 0.5 * (p.mean(axis=0) - tgt + reg * bias)
        bias -= bias.mean()
    return (bias * T).astype(np.float32)


def train_view(Xtr, ytr, wtr, Xva, yva, C, o, rng, log, Qtr=None, Qva=None, subgroups=None, kd_Y=None, view_idx=0):
    D = Xtr.shape[1]
    conv = Qtr is not None
    if conv:
        sizes = [D + 2 * o.conv_k] + [int(h) for h in o.hidden.split(',') if h] + [C]
        net = ConvMLP(sizes, rng, o.conv_k, 2, o.conv_l)
    else:
        sizes = [D] + [int(h) for h in o.hidden.split(',') if h] + [C]
        net = MLP(sizes, rng)
    opt = Adam(net.params(), o.lr, o.wd)
    decay = [True] * len(net.W) + [False] * len(net.b) + ([True, False] if conv else [])
    n = len(Xtr)
    eps = o.smooth
    Yall = np.full((C, C), eps / C, np.float32) + np.eye(C, dtype=np.float32) * (1 - eps)
    steps = max(1, (n + o.bs - 1) // o.bs)
    w_mean = float(wtr.mean())
    warmup = max(0, int(o.warmup))
    swa_start = int(o.epochs * (1.0 - o.swa_frac)) if o.swa_frac > 0 else o.epochs + 1
    swa_states = []
    # View 3 OFDM standards separate by sharp 1-bin cyclic-prefix peaks: avoid heavy mixup/in_drop there
    in_drop = min(o.in_drop, 0.05) if view_idx == 3 else o.in_drop
    mixup_a = 0.0 if view_idx == 3 else o.mixup
    best, best_state, best_ep, bad = -1e9, None, 0, 0
    for ep in range(o.epochs):
        if warmup > 0 and ep < warmup:
            lr = o.lr * (ep + 1) / warmup
        else:
            prog = (ep - warmup) / max(o.epochs - warmup, 1)
            lr = o.lr * (0.5 * (1 + np.cos(np.pi * prog))) + 1e-5
        perm = rng.permutation(n)
        tl = 0.0
        nb = 0
        for s in range(steps):
            idx = perm[s * o.bs:(s + 1) * o.bs]
            if len(idx) < 16 and steps > 1:
                continue
            Xb = Xtr[idx].copy() if (mixup_a > 0 or o.in_noise > 0 or in_drop > 0 or o.group_drop > 0) else Xtr[idx]
            Yb = Yall[ytr[idx]]
            wb = wtr[idx]
            kd_b = kd_Y[idx] if kd_Y is not None else None
            if not conv:
                if mixup_a > 0 and rng.random() < 0.5:
                    lam = np.float32(rng.beta(mixup_a, mixup_a))
                    lam1 = np.float32(1.0) - lam
                    p2 = rng.permutation(len(idx))
                    Xb = lam * Xb + lam1 * Xb[p2]
                    Yb = lam * Yb + lam1 * Yb[p2]
                    wb = lam * wb + lam1 * wb[p2]
                    if kd_b is not None:
                        kd_b = lam * kd_b + lam1 * kd_b[p2]
                if o.in_noise > 0:
                    Xb += rng.standard_normal(Xb.shape, dtype=np.float32) * np.float32(o.in_noise)
                if in_drop > 0:
                    m_in = (rng.random(Xb.shape, dtype=np.float32) >= np.float32(in_drop)).astype(np.float32) * np.float32(1.0 / (1.0 - in_drop))
                    Xb *= m_in
                if o.group_drop > 0 and subgroups:
                    for a, b in subgroups:
                        if rng.random() < o.group_drop:
                            Xb[rng.random(len(idx)) < 0.5, a:b] = 0.0
                loss, grads = net.loss_grad(
                    Xb, Yb, wb, o.dropout, rng,
                    w_norm=w_mean * len(idx),
                    kd_Y=kd_b, kd_alpha=o.kd_alpha if kd_b is not None else 0.0, kd_T=o.kd_temp,
                )
            else:
                loss, grads = net.loss_grad(Xb, seq_of(Qtr[idx]), Yb, wb, o.dropout, rng)
            if o.grad_clip > 0:
                gn = np.sqrt(sum(float(np.sum(g * g)) for g in grads))
                if gn > o.grad_clip:
                    sc = np.float32(o.grad_clip / (gn + 1e-12))
                    grads = [g * sc for g in grads]
            opt.step(grads, lr, decay)
            tl += loss
            nb += 1
        if len(Xva):
            Lva = net.logits2(Xva, Qva) if conv else net.logits(Xva)
            pv = Lva.argmax(axis=1)
            rec = [np.mean(pv[yva == c] == c) for c in range(C) if np.any(yva == c)]
            mrec = float(np.mean(rec))
            top1 = float(np.mean(pv == yva))
            Pva = softmax(Lva, 1.0)
            nll = float(-np.mean(np.log(np.maximum(Pva[np.arange(len(yva)), yva], 1e-12))))
            score = 0.5 * mrec + 0.5 * top1 - 0.05 * nll
        else:
            mrec = top1 = 0.0
            score = -tl
        log('    epoch %2d  lr %.5f  loss %.4f  val top1 %.4f  macro recall %.4f' % (ep + 1, lr, tl / max(nb, 1), top1, mrec))
        if score > best:
            best, best_ep, bad = score, ep, 0
            best_state = ([w.copy() for w in net.W], [b.copy() for b in net.b],
                          (net.Wc.copy(), net.bc.copy()) if conv else None)
        else:
            bad += 1
            if o.patience > 0 and bad >= o.patience and ep < swa_start:
                break
        if ep >= swa_start:
            swa_states.append(([w.copy() for w in net.W], [b.copy() for b in net.b],
                               (net.Wc.copy(), net.bc.copy()) if conv else None))
    net.W, net.b = best_state[0], best_state[1]
    if conv:
        net.Wc, net.bc = best_state[2]
    chosen = 'epoch %d' % (best_ep + 1)
    if swa_states and len(Xva):
        swa_W = [np.mean([st[0][i] for st in swa_states], axis=0) for i in range(len(net.W))]
        swa_b = [np.mean([st[1][i] for st in swa_states], axis=0) for i in range(len(net.b))]
        old_W, old_b = net.W, net.b
        net.W, net.b = swa_W, swa_b
        if conv:
            old_c = (net.Wc, net.bc)
            net.Wc = np.mean([st[2][0] for st in swa_states], axis=0)
            net.bc = np.mean([st[2][1] for st in swa_states], axis=0)
        Lva_s = net.logits2(Xva, Qva) if conv else net.logits(Xva)
        pvs = Lva_s.argmax(axis=1)
        mrec_s = float(np.mean([np.mean(pvs[yva == c] == c) for c in range(C) if np.any(yva == c)]))
        top1_s = float(np.mean(pvs == yva))
        Pva_s = softmax(Lva_s, 1.0)
        nll_s = float(-np.mean(np.log(np.maximum(Pva_s[np.arange(len(yva)), yva], 1e-12))))
        sc_s = 0.5 * mrec_s + 0.5 * top1_s - 0.05 * nll_s
        if sc_s >= best:
            best, chosen = sc_s, 'SWA (%d epochs)' % len(swa_states)
        else:
            net.W, net.b = old_W, old_b
            if conv:
                net.Wc, net.bc = old_c
    log('    selected %s (val score %.4f)' % (chosen, best))
    return net


def fit_temperature(logits, y):
    if not len(y):
        return 1.0
    best = (1e9, 1.0)
    for lt in np.linspace(np.log(0.3), np.log(5.0), 61):
        T = float(np.exp(lt))
        p = softmax(logits, T)
        nll = -np.mean(np.log(np.maximum(p[np.arange(len(y)), y], 1e-12)))
        best = min(best, (nll, T))
    return best[1]


SPLIT_WORK = [default_work()]
NO_MERGE = [False]     # fit --no-merge: train merged_into classes as their own (an experiment)


def split_of(clips):
    """0 train, 1 val, 2 test - by bank clip, stratified per class: of each class's
    clips (sorted by a hash of their name) every 10th from the 1st is test, every
    10th from the 2nd val (so a class with >= 3 clips has test and val clips);
    spurs and none (no clip) by capture"""
    clips = np.asarray(clips)
    out = np.zeros(len(clips), np.int8)
    uniq = np.unique(clips)
    # the bank's whole clip list decides (the same split in every dataset)
    allc = set(uniq)
    try:
        allc |= {m['clip'] for m in json.load(open(os.path.join(SPLIT_WORK[0], 'bank', 'index.json')))}
    except (OSError, ValueError):
        pass
    by = {}
    for c in sorted(allc):
        key = c.rsplit('_', 1)[0] if '_' in c and not c.startswith(('spur-', 'cap-')) else '#'
        by.setdefault(key, []).append(c)
    sp = {}
    for key, cs in by.items():
        cs = sorted(cs, key=lambda c: zlib.crc32(c.encode()))
        for k, c in enumerate(cs):
            if key == '#':
                h = zlib.crc32(c.encode()) % 10
                sp[c] = 2 if h == 0 else 1 if h == 1 else 0
            else:
                sp[c] = 2 if k % 10 == 0 else 1 if k % 10 == 1 else 0
    for c in uniq:
        out[clips == c] = sp[c]
    return out


def merges(lab):
    """label index -> label index of the class it is merged into (classes.json
    "merged_into": classes the features cannot tell apart in the receiver's 2.4 MHz)"""
    m = np.arange(len(lab))
    for c in load_classes():
        if c.get('merged_into') and not NO_MERGE[0]:
            m[lab.index(c['id'])] = lab.index(c['merged_into'])
    return m


def load_data(path, lab):
    """a dataset cache (one or several .npz joined by commas) with the merges applied"""
    parts = [dict(np.load(p, allow_pickle=False)) for p in path.split(',')]
    for p in parts:
        drop_none_near_strong(p, lab)
    keys = set.intersection(*[set(p) for p in parts]) - {'_n_near'}
    z = {k: np.concatenate([p[k] for p in parts]) for k in keys}
    m = merges(lab)
    y = z['y'].astype(np.int64)
    z['y'] = np.where(y >= 0, m[np.maximum(y, 0)], y).astype(np.int16)
    z['T_cls'] = m[z['T_cls']]
    # a piece of a wide signal in a narrow view (a DVB-T pilot, a DME lobe, an ADS-B
    # pulse spectrum's side): a class whose narrowest occupied bandwidth is more than
    # twice the widest this view takes cannot be a signal of its own there - it is
    # trained as none (the page then shows no stray wide-class label on a narrow track)
    occ_lo = np.array([float((c.get('occ_bw_hz') or [0, 0])[0]) for c in load_classes()])
    vmax = np.array([0.45 * 2.4e6 / d for d in (100, 25, 5, 1)])
    view = z['det'][:, 7].astype(int)
    yy = z['y'].astype(np.int64)
    bad = (yy >= 0) & (view < 3) & (occ_lo[np.maximum(yy, 0)] > 2.0 * vmax[view])   # (the widest view takes anything)
    z['y'] = np.where(bad, lab.index('none'), yy).astype(np.int16)
    z['n_view_impossible'] = int(bad.sum())
    z['n_none_near_strong'] = sum(p.get('_n_near', 0) for p in parts)
    return z


def drop_none_near_strong(p, lab):
    """'none' near a strong signal is dropped (match_capture's near_strong; caches
    ingested before that rule get it here from their truth arrays) - per cache
    (capture indices repeat between caches)"""
    ni = lab.index('none')
    idx = np.flatnonzero(p['y'] == ni)
    if not len(idx) or 'T_lo' not in p:
        return
    by = {}
    for k, c in enumerate(p['T_cap']):
        by.setdefault(int(c), []).append(k)
    det = p['det']
    drop = []
    for i in idx:
        a = det[i, 0] - 0.5 * max(det[i, 1], 100.0)
        b = det[i, 0] + 0.5 * max(det[i, 1], 100.0)
        for k in by.get(int(p['cap'][i]), []):
            half = max(0.5 * (p['T_hi'][k] - p['T_lo'][k]), 0.5 * p['T_bw'][k], 100.0)
            mid = 0.5 * (p['T_hi'][k] + p['T_lo'][k])
            if p['T_on_air'][k] > 0 and (near_strong(a, b, det[i, 2], mid - half, mid + half, p['T_snr'][k]) or
                                         near_strong(a, b, det[i, 2], -mid - half, -mid + half, p['T_snr'][k])):   # (or its IQ image)
                drop.append(i)
                break
    y = p['y'].copy()
    y[np.array(drop, dtype=np.int64)] = -1
    p['y'] = y
    p['_n_near'] = len(drop)


def cmd_fit(o):
    SPLIT_WORK[0] = o.work
    NO_MERGE[0] = o.no_merge
    t_start = time.time()
    lab = label_ids()
    classes = load_classes()
    by_id = {c['id']: c for c in classes}
    rep = []

    def log(s=''):
        print(s, flush=True)
        rep.append(s)
    z = load_data(o.data, lab)
    zt = load_data(o.test, lab) if o.test else None
    D = z['X'].shape[1]
    D_full = D + (z['Q'].shape[1] if 'Q' in z else 0)
    sp = split_of(z['clip'])
    keep = z['y'] >= 0
    if o.min_cover_t > 0:
        frag = (z['tidx'] >= 0) & (z['cov'][:, 1] < o.min_cover_t)
        keep &= ~frag
    view = z['det'][:, 7].astype(int)
    rng = np.random.default_rng(o.seed)
    layout = model_io.layout_from_tool(TOOL)
    if o.drop_edge_none:
        # (an ablation) the composer's band-edge receiver humps out of training
        d_ = z['det']
        m_ = (z['y'] == lab.index('none')) & (np.abs(d_[:, 0]) > 1.02e6) & (np.abs(d_[:, 0]) < 1.14e6) & (d_[:, 1] <= 40e3)
        z['y'][m_] = -1
        keep &= ~m_
        log('dropped %d none detections at the band edge' % int(m_.sum()))
    if o.drop_groups:
        # feature groups the model must not use (set to 0: their std becomes 0 - ignored)
        for g in layout['groups']:
            if g['name'] in o.drop_groups.split(',') and g['offset'] + g['length'] <= z['X'].shape[1]:
                for zz_ in [z] + ([zt] if zt is not None else []):
                    zz_['X'][:, g['offset']:g['offset'] + g['length']] = 0
    log('sigclass training %s - data %s (%d detections, %d labelled), test %s' % (
        datetime.datetime.now().strftime('%Y-%m-%d %H:%M'), o.data, len(z['y']), int(keep.sum()), o.test or '(the data file\'s test clips)'))
    log('layout %s, dim %d (%d + the symbol sequence %d); MLP %s-C, epochs %d, lr %g, wd %g, dropout %g, smoothing %g, '
        'class weight power %g; front end in views %s (%d filters x %d taps)' % (
            layout['hash'], D_full, D, D_full - D, o.hidden.replace(',', '-'), o.epochs, o.lr, o.wd, o.dropout, o.smooth, o.cw_power,
            o.conv_views if 'Q' in z else '-', o.conv_k, o.conv_l))
    views = {}
    vinfo = {}
    test_pack = []
    val_pack = []
    # classes kept out of a view's model even with enough examples there (--exclude-view-classes)
    excl = {}
    for part in filter(None, (o.exclude_view_classes or '').split(';')):
        vv, cs = part.split(':', 1)
        excl[int(vv)] = set(cs.split(','))
    if excl:
        log('kept out of a view: %s' % '; '.join('view %d: %s' % (k, ','.join(sorted(s))) for k, s in sorted(excl.items())))
    for v in range(NUM_VIEWS):
        mv = keep & (view == v)
        ytr_all = z['y'][mv & (sp == 0)]
        cnt = np.bincount(ytr_all, minlength=len(lab))
        cls_v = [c for c in range(len(lab)) if cnt[c] >= o.min_examples and lab[c] not in excl.get(v, ())]
        if len(cls_v) < 2:
            log('view %d: too few classes (%d) - no model' % (v, len(cls_v)))
            continue
        remap = -np.ones(len(lab), int)
        remap[cls_v] = np.arange(len(cls_v))
        sel = mv & (remap[np.maximum(z['y'], 0)] >= 0)

        use_conv = 'Q' in z and str(v) in o.conv_views.split(',')

        def take(mask):
            return z['X'][mask].astype(np.float32), remap[z['y'][mask]], (z['Q'][mask] if use_conv else None)
        Xtr, ytr, Qtr = take(sel & (sp == 0))
        Xva, yva, Qva = take(sel & (sp == 1))
        if o.limit and len(Xtr) > o.limit:
            ii = rng.choice(len(Xtr), o.limit, replace=False)
            Xtr, ytr = Xtr[ii], ytr[ii]
            Qtr = Qtr[ii] if use_conv else None
        Xtr = np.where(np.isfinite(Xtr), Xtr, 0)
        Xva = np.where(np.isfinite(Xva), Xva, 0)
        mean = Xtr.mean(axis=0)
        std = Xtr.std(axis=0)
        subgroups = semantic_subgroups(layout, D)
        std = np.where(std < 1e-6, 0.0, np.maximum(std, o.std_floor))
        if o.group_balance > 0:
            for a, b in subgroups:
                std[a:b] *= ((b - a) / 24.0) ** o.group_balance
        inv = np.where(std > 0, 1.0 / np.where(std > 0, std, 1), 0.0).astype(np.float32)
        Ztr = ((Xtr - mean) * inv).astype(np.float32)
        Zva = ((Xva - mean) * inv).astype(np.float32)
        cc = np.bincount(ytr, minlength=len(cls_v)).astype(np.float64)
        cwp = min(o.cw_power, 0.35) if v == 3 else o.cw_power
        cw = (cc.sum() / np.maximum(cc, 1) / len(cls_v)) ** cwp
        if o.max_weight > 0:
            cw = np.minimum(cw, o.max_weight)
        if lab.index('none') in cls_v:     # the hidden class: a false label is very visible on the page
            ni = cls_v.index(lab.index('none'))
            if o.cap_small_none and cc[ni] < 500:
                cw[ni] = min(cw[ni] * 1.2, o.max_weight if o.max_weight > 0 else 4.0)
            else:
                cw[ni] *= o.none_weight
        wtr = cw[ytr].astype(np.float32)
        kd_Y = None
        if not use_conv and str(v) in o.kd_views.split(','):
            kd_Y = compute_hgb_kd(Xtr, ytr, wtr, len(cls_v), o.kd_temp, o.seed + v, log)
        log('view %d (%s): %d classes, train %d, val %d' % (v, VIEW_NAME[v], len(cls_v), len(Ztr), len(Zva)))
        net = train_view(Ztr, ytr, wtr, Zva, yva, len(cls_v), o, rng, log, Qtr, Qva, subgroups=subgroups, kd_Y=kd_Y, view_idx=v)
        Lva = net.logits2(Zva, Qva) if use_conv else net.logits(Zva)
        T = fit_temperature(Lva, yva)
        if o.fit_bias and len(yva):
            db = fit_logit_bias(Lva, yva, T, reg=0.05)
            net.b[-1] = (net.b[-1] + db).astype(np.float32)
            Lva = Lva + db
        log('    temperature %.3f' % T)
        layers = [{'W': W, 'b': b, 'act': 'relu' if i + 1 < len(net.W) else 'none'} for i, (W, b) in enumerate(zip(net.W, net.b))]
        # the model file reads the full feature vector (D_full: the sequence is the last
        # group): with the front end the MLP takes the rest + the pooled outputs; without it
        # the rest only (front end 2: the slice is not read)
        nseq = D_full - D
        mean_f = np.concatenate([mean, np.zeros(nseq, np.float32)])
        std_f = np.concatenate([std, np.zeros(nseq, np.float32)])
        views[v] = {'classes': [{'id': lab[c], 'name': by_id[lab[c]]['name']} for c in cls_v], 'mean': mean_f, 'std': std_f,
                    'temperature': T, 'layers': layers}
        if not use_conv and nseq:
            views[v]['skip'] = {'off': D, 'S': nseq // 2, 'C': 2}     # the sequence not read (format 2, front end 2)
        if use_conv:
            views[v]['conv'] = {'off': D, 'S': nseq // 2, 'C': 2, 'W': net.Wc.reshape(o.conv_k, 2, o.conv_l), 'b': net.bc,
                                'pools': 2, 'pmean': np.zeros(2 * o.conv_k, np.float32), 'pstd': np.ones(2 * o.conv_k, np.float32)}
            log('    front end: Conv1D 2 x %d -> %d filters, max + mean pooled' % (o.conv_l, o.conv_k))
        vinfo[v] = {'classes': [lab[c] for c in cls_v], 'train': int(len(Ztr)), 'val': int(len(Zva)), 'temperature': T}
        val_pack.append((v, cls_v, softmax(Lva, T), np.array(cls_v)[yva], z, np.nonzero(sel & (sp == 1))[0]))
        # test: the test file's test-clip detections (else the data file's)
        zz = zt if zt is not None else z
        spz = split_of(zz['clip'])
        keepz = (zz['y'] >= 0) & (zz['det'][:, 7].astype(int) == v) & (spz == 2)
        idx = np.nonzero(keepz)[0]
        Xte = zz['X'][idx].astype(np.float32)
        Xte = np.where(np.isfinite(Xte), Xte, 0)
        Zte = ((Xte - mean) * inv).astype(np.float32)
        if not len(idx):
            P = np.zeros((0, len(cls_v)))
        elif use_conv:
            P = softmax(net.logits2(Zte, zz['Q'][idx]), T)
        else:
            P = softmax(net.logits(Zte), T)
        test_pack.append((v, cls_v, P, zz['y'][idx], zz, idx))
    # min_confidence on val: shown = predicted not none and p >= thr; precision >= 95 %
    none_i = lab.index('none')
    allp, allok = [], []
    for v, cls_v, P, yv, zz, idx in val_pack:
        if not len(P):
            continue
        pred = np.array(cls_v)[P.argmax(axis=1)]
        truth = yv
        shown = pred != none_i
        allp.append(P.max(axis=1)[shown])
        allok.append((pred == truth)[shown])
    allp = np.concatenate(allp)
    allok = np.concatenate(allok)
    thr = 0.0
    for t in np.linspace(0.0, 0.99, 100):
        s = allp >= t
        if s.sum() and allok[s].mean() >= o.precision:
            thr = float(t)
            break
    log()
    log('min_confidence %.2f: val precision of the shown labels %.3f at %.1f %% of them' % (
        thr, allok[allp >= thr].mean() if np.any(allp >= thr) else float('nan'), 100 * np.mean(allp >= thr)))
    meta = {'classes': classes, 'bands': json.load(open(os.path.join(HERE, 'classes.json'))).get('bands', []),
            'trained': datetime.datetime.now().strftime('%Y-%m-%d'), 'min_confidence': round(thr, 3),
            'layout_hash': layout['hash'], 'views': {str(k): vv for k, vv in vinfo.items()},
            'dataset': {'file': os.path.basename(o.data), 'detections': int(len(z['y'])), 'captures': int(len(np.unique(z['cap'])))},
            'trainer': {'hidden': o.hidden, 'epochs': o.epochs, 'lr': o.lr, 'wd': o.wd, 'dropout': o.dropout, 'smoothing': o.smooth,
                        'cw_power': o.cw_power, 'none_weight': o.none_weight, 'seed': o.seed},
            'notes': 'none = a detection that is no signal (hidden); unk_* = unknown families. Display a label only at '
                     'p >= min_confidence.'}
    model_io.write_model(o.model, meta, views, layout)
    log('model -> %s (%.2f MB)' % (o.model, os.path.getsize(o.model) / 1e6))
    report(test_pack, lab, thr, log, z if zt is None else zt)
    log()
    log('fit took %.0f s' % (time.time() - t_start))
    if o.report:
        with open(o.report, 'w') as fh:
            fh.write('\n'.join(rep) + '\n')


def report(packs, lab, thr, log, zz):
    none_i = lab.index('none')
    log()
    log('=== TEST (clips disjoint from training) ===')
    tot_n = tot1 = tot3 = 0
    allc = {}
    conf = {}
    snr_bins = [-10, 0, 5, 10, 15, 20, 25, 50]
    acc_snr = np.zeros((len(snr_bins) - 1, 2))
    for v, cls_v, P, y, z, idx in packs:
        if not len(P):
            continue
        ytrue = np.asarray(y)
        order = np.argsort(-P, axis=1)
        top1 = np.array(cls_v)[order[:, 0]]
        top3 = np.array(cls_v)[order[:, :3]]
        ok1 = top1 == ytrue
        ok3 = np.any(top3 == ytrue[:, None], axis=1)
        rec = {c: np.mean(ok1[ytrue == c]) for c in set(ytrue)}
        prec = {c: np.mean(ytrue[top1 == c] == c) for c in set(top1)}
        log('view %d (%s): %d test detections, top-1 %.3f, top-3 %.3f, macro recall %.3f, macro precision %.3f' % (
            v, VIEW_NAME[v], len(y), ok1.mean(), ok3.mean(), np.mean(list(rec.values())), np.mean(list(prec.values()))))
        tot_n += len(y)
        tot1 += ok1.sum()
        tot3 += ok3.sum()
        for c in set(ytrue) | set(top1):
            a = allc.setdefault(c, [0, 0, 0])
            a[0] += int(np.sum(ytrue == c))
            a[1] += int(np.sum((ytrue == c) & ok1))
            a[2] += int(np.sum(top1 == c))
        for t, p in zip(ytrue, top1):
            if t != p:
                conf[(t, p)] = conf.get((t, p), 0) + 1
        ts = z['tsnr'][idx]
        for k in range(len(snr_bins) - 1):
            m = (ts >= snr_bins[k]) & (ts < snr_bins[k + 1])
            acc_snr[k] += (ok1[m].sum(), m.sum())
    if not tot_n:
        log('no test data')
        return
    log('overall: %d test detections, top-1 %.3f, top-3 %.3f' % (tot_n, tot1 / tot_n, tot3 / tot_n))
    recs = [a[1] / a[0] for c, a in allc.items() if a[0]]
    precs = [a[1] / a[2] for c, a in allc.items() if a[2]]
    log('macro recall %.3f, macro precision %.3f (over %d classes)' % (np.mean(recs), np.mean(precs), len(recs)))
    log()
    log('%-11s %7s %7s %7s' % ('class', 'n', 'recall', 'prec'))
    for c in sorted(allc, key=lambda c: lab[c]):
        a = allc[c]
        log('%-11s %7d %7s %7s' % (lab[c], a[0], '%.3f' % (a[1] / a[0]) if a[0] else '-', '%.3f' % (a[1] / a[2]) if a[2] else '-'))
    log()
    log('30 largest confusions (true -> predicted: count, share of the true class):')
    for (t, p), n in sorted(conf.items(), key=lambda kv: -kv[1])[:30]:
        log('  %-10s -> %-10s %6d  %5.1f %%' % (lab[t], lab[p], n, 100.0 * n / allc[t][0]))
    log()
    log('accuracy vs truth SNR (labelled signals, none excluded):')
    for k in range(len(snr_bins) - 1):
        if acc_snr[k, 1]:
            log('  %4d..%3d dB: %6d  top-1 %.3f' % (snr_bins[k], snr_bins[k + 1], acc_snr[k, 1], acc_snr[k, 0] / acc_snr[k, 1]))
    # open set
    log()
    log('open set: how unk_* and none test detections are labelled (top-1, share):')
    for c in [i for i, l in enumerate(lab) if l.startswith('unk_') or l == 'none']:
        rows = []
        for v, cls_v, P, y, z, idx in packs:
            if not len(P):
                continue
            ytrue = np.asarray(y)
            top1 = np.array(cls_v)[P.argmax(axis=1)]
            m = ytrue == c
            rows += list(zip(top1[m], P.max(axis=1)[m]))
        if not rows:
            continue
        cnt = {}
        for p, _ in rows:
            cnt[p] = cnt.get(p, 0) + 1
        known = sum(n for p, n in cnt.items() if not (lab[p].startswith('unk_') or lab[p] == 'none'))
        known_shown = sum(1 for p, q in rows if not (lab[p].startswith('unk_') or lab[p] == 'none') and q >= thr)
        log('  %-10s n %6d: %s | as a known class %.1f %% (shown at min_confidence %.1f %%)' % (
            lab[c], len(rows), ', '.join('%s %.1f%%' % (lab[p], 100.0 * n / len(rows)) for p, n in sorted(cnt.items(), key=lambda kv: -kv[1])[:5]),
            100.0 * known / len(rows), 100.0 * known_shown / len(rows)))
    # detection ceiling
    log()
    log('detection ceiling (test-file truths on air >= 10 %% and >= 50 %% in band; detected = a detection matched it):')
    tc, ts, ton, tib, td = zz['T_cls'], zz['T_snr'], zz['T_on_air'], zz['T_in_band'], zz['T_det_view']
    m0 = (ton >= 0.1) & ((tib >= 0.5) | (tib < 0))
    bins = [-10, 0, 5, 10, 20, 50]
    log('  %-11s %6s %6s ' % ('class', 'n', 'det') + ' '.join('%7s' % ('%d..%d' % (bins[k], bins[k + 1])) for k in range(len(bins) - 1)))
    for c in range(len(lab)):
        m = m0 & (tc == c)
        if not m.any():
            continue
        cells = []
        for k in range(len(bins) - 1):
            mm = m & (ts >= bins[k]) & (ts < bins[k + 1])
            cells.append('%7s' % ('%.2f' % np.mean(td[mm] >= 0) if mm.sum() >= 5 else '-'))
        log('  %-11s %6d %6.3f ' % (lab[c], m.sum(), np.mean(td[m] >= 0)) + ' '.join(cells))
    m = m0
    log('  %-11s %6d %6.3f' % ('all', m.sum(), np.mean(td[m] >= 0)))


def cmd_ensemble(o):
    """one model file (format 4) from several fits of the same data: per view the members'
    probabilities averaged; min_confidence refitted on the val split as cmd_fit does it
    (averaged probabilities are softer than one fit's); the per-class thresholds come after
    (thresholds.py)"""
    SPLIT_WORK[0] = o.work
    lab = label_ids()
    metas = [model_io.read_model(m) for m in o.models]
    meta = metas[0][0]
    views = {}
    for v in metas[0][1]:
        mem = []
        for _, V, _ in metas:
            if v not in V:
                sys.exit('%s has no view %d' % (o.models[len(mem)], v))
            mem += V[v]['members'] if 'members' in V[v] else [V[v]]
        views[v] = {'members': mem, 'classes': mem[0]['classes']}
    z = load_data(o.data, lab)
    sp = split_of(z['clip'])
    view = z['det'][:, 7].astype(int)
    none_i = lab.index('none')
    allp, allok = [], []
    for v, vm in views.items():
        ids = np.array([lab.index(c['id']) for c in vm['classes']])
        m = np.flatnonzero((sp == 1) & (view == v) & (z['y'] >= 0))
        for a in range(0, len(m), 4000):
            idx = m[a:a + 4000]
            Xf = z['X'][idx].astype(np.float64)
            if 'Q' in z:
                Xf = np.concatenate([Xf, z['Q'][idx].astype(np.float64) / 127.0], axis=1)
            P = model_io.forward(vm, Xf)
            pred = ids[P.argmax(axis=1)]
            shown = pred != none_i
            allp.append(P.max(axis=1)[shown])
            allok.append((pred == z['y'][idx])[shown])
    allp, allok = np.concatenate(allp), np.concatenate(allok)
    thr = 0.0
    for t in np.linspace(0.0, 0.99, 100):
        s_ = allp >= t
        if s_.sum() and allok[s_].mean() >= o.precision:
            thr = float(t)
            break
    meta['min_confidence'] = round(thr, 3)
    meta['ensemble'] = {'members': len(o.models), 'fits': [os.path.basename(m) for m in o.models],
                        'seeds': [(mm[0].get('trainer') or {}).get('seed') for mm in metas]}
    for c in meta.get('classes', []):
        c.pop('min_p', None)
    model_io.write_model(o.out, meta, views, model_io.layout_from_tool(TOOL))
    print('%s: %d members a view, min_confidence %.2f (val precision %.3f at %.1f %% of the shown labels)' % (
        o.out, len(o.models), thr, allok[allp >= thr].mean(), 100 * np.mean(allp >= thr)))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    g = sub.add_parser('gen')
    g.add_argument('--name', required=True)
    g.add_argument('--count', type=int, required=True)
    g.add_argument('--first', type=int, default=0)
    g.add_argument('--seed', type=int, default=1)
    g.add_argument('--batch', type=int, default=400)
    g.add_argument('--jobs', type=int, default=10)
    g.add_argument('--consumers', type=int, default=2)
    g.add_argument('--classes', default='')
    g.add_argument('--shm', default='/dev/shm/kraken_sigclass')
    i = sub.add_parser('ingest')
    i.add_argument('batch')
    i.add_argument('--ds', required=True)
    b = sub.add_parser('build')
    b.add_argument('--name', action='append', required=True)
    b.add_argument('--out', required=True)
    f = sub.add_parser('fit')
    f.add_argument('--data', required=True)
    f.add_argument('--test', default='')
    f.add_argument('--model', default=os.path.join(REPO, 'sigclass.model'))
    f.add_argument('--report', default='')
    f.add_argument('--hidden', default='384,192')
    f.add_argument('--epochs', type=int, default=50)
    f.add_argument('--patience', type=int, default=12)
    f.add_argument('--warmup', type=int, default=3)
    f.add_argument('--bs', type=int, default=512)
    f.add_argument('--lr', type=float, default=1.5e-3)
    f.add_argument('--wd', type=float, default=1.2e-2)
    f.add_argument('--dropout', type=float, default=0.30)
    f.add_argument('--in-drop', type=float, default=0.12, help='input feature dropout (clamped <=0.05 on view 3)')
    f.add_argument('--in-noise', type=float, default=0.06, help='Gaussian noise added to standardised inputs')
    f.add_argument('--group-drop', type=float, default=0.06, help='per-subgroup dropout probability')
    f.add_argument('--mixup', type=float, default=0.15, help='Beta mixup alpha (disabled on view 3)')
    f.add_argument('--grad-clip', type=float, default=5.0, help='global L2 gradient norm clip (0 = off)')
    f.add_argument('--swa-frac', type=float, default=0.25, help='average checkpoints over final fraction of epochs (0 = off)')
    f.add_argument('--std-floor', type=float, default=0.05, help='minimum feature std (prevents OOD z-score explosion)')
    f.add_argument('--group-balance', type=float, default=0.30, help='subgroup energy balancing exponent (0 = off)')
    f.add_argument('--max-weight', type=float, default=5.0, help='maximum per-class loss weight cap (0 = uncapped)')
    f.add_argument('--no-cap-small-none', dest='cap_small_none', action='store_false',
                   help='do not cap none weight when none has <500 examples (view 3)')
    f.add_argument('--no-fit-bias', dest='fit_bias', action='store_false',
                   help='skip post-hoc L2-regularised per-class logit bias calibration on val')
    f.add_argument('--kd-views', default='none', help='views distilled from 3-fold OOF HGB teacher (e.g. "3" or "0,3"; requires sklearn)')
    f.add_argument('--kd-alpha', type=float, default=0.65, help='weight of teacher KL term in distillation')
    f.add_argument('--kd-temp', type=float, default=2.0, help='distillation temperature')
    f.add_argument('--smooth', type=float, default=0.02)
    f.add_argument('--cw-power', type=float, default=0.50)
    f.add_argument('--min-examples', type=int, default=100)
    # (2026-11-22) the 12.5 kHz channel classes stay out of view 1 (96 kHz) even when it has
    # enough of them: the analyzer's second look in view 0 takes view 0's answer only for a
    # class view 1's model lacks - the rule was validated with them absent there
    f.add_argument('--exclude-view-classes', default='1:dmr,p25p1,p25p2,nxdn,ysf,dstar,m17,mpt1327,nfm_voice,aprs',
                   help="'V:a,b;V:c' - classes kept out of view V's model ('' = none)")
    f.add_argument('--min-cover-t', type=float, default=0.0, help='drop fragment detections covering less of their truth')
    f.add_argument('--precision', type=float, default=0.95)
    f.add_argument('--none-weight', type=float, default=1.0, help='extra loss weight of the none class')
    f.add_argument('--no-merge', action='store_true', help='train merged_into classes (DVB-T2, ISDB-T) as their own - to test whether they separate')
    f.add_argument('--limit', type=int, default=0, help='at most this many training examples per view (learning curve)')
    f.add_argument('--seed', type=int, default=1)
    f.add_argument('--conv-views', default='0,1', help='views with the symbol-sequence front end (layout v3 caches)')
    f.add_argument('--drop-groups', default='', help='feature groups to leave out (an ablation)')
    f.add_argument('--drop-edge-none', action='store_true', help='leave the band-edge none detections out (an ablation)')
    f.add_argument('--conv-k', type=int, default=32)
    f.add_argument('--conv-l', type=int, default=24)
    sub.add_parser('gradcheck')
    e = sub.add_parser('ensemble', help='fits of the same data -> one averaged model (format 4)')
    e.add_argument('out')
    e.add_argument('models', nargs='+')
    e.add_argument('--data', required=True)
    e.add_argument('--precision', type=float, default=0.95)
    for p in (g, i, b, f, e):
        p.add_argument('--work', default=default_work())
    o = ap.parse_args()
    if o.cmd == 'gen':
        cmd_gen(o)
    elif o.cmd == 'ingest':
        ingest(o.batch, o.ds)
    elif o.cmd == 'build':
        cmd_build(o)
    elif o.cmd == 'fit':
        cmd_fit(o)
    elif o.cmd == 'gradcheck':
        cmd_gradcheck(o)
    elif o.cmd == 'ensemble':
        cmd_ensemble(o)


if __name__ == '__main__':
    main()
