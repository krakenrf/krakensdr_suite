"""Per-class "sure" thresholds (meta classes[i]["min_p"]) for a model, from the tuning data only: the
synthetic val split (V) and HALF A of the real rows of one eval_real group (--real-group: native = the own
captures, the recipe until 2026-11-21; confirmed = the decoder-confirmed public recordings, a global recipe
that uses no own capture) - half A = crc32(entry id) even, half B stays test data. Rule per shown class c: the lowest t >= min_confidence at which the val labels c
with p >= t are >= PREC right; then raised above every native-A label c that was wrong at p (+0.01,
capped at 1.01 = never sure) - wrong at an identified signal or drawn where none is (false_tracks).
Writes the model (format 3) with the thresholds and classes.json's RF table in its metadata; run
eval_real.py on it WITH the RF mask (the receiver's default).
  thresholds.py MODEL_IN MODEL_OUT DATA.npz[,..] EVAL_TABLE.tsv [--prec 0.95] [--work DIR] [--real-group native|confirmed]
(numpy only; the shipped model: --prec 0.95)"""
import argparse
import csv
import json
import math
import os
import sys
import zlib
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import model_io
import train


def wilson_lcb(k, n, z=1.28):
    """One-sided Wilson lower confidence bound for k successes in n trials."""
    if n <= 0:
        return 1.0
    p = k / n
    den = 1.0 + z * z / n
    cen = p + z * z / (2.0 * n)
    rad = z * math.sqrt((p * (1.0 - p) + z * z / (4.0 * n)) / n)
    return (cen - rad) / den


ap = argparse.ArgumentParser()
ap.add_argument('model_in')
ap.add_argument('model_out')
ap.add_argument('data')
ap.add_argument('native')
ap.add_argument('--prec', type=float, default=0.95)
ap.add_argument('--work', default=None)
ap.add_argument('--real-group', default='native', choices=['native', 'confirmed'],
                help='the eval_real group whose half A raises the thresholds (native: own captures; confirmed: public)')
ap.add_argument('--real-mode', default='strict', choices=['strict', 'wilson'],
                help='strict: raise above every half-A wrong label (max+0.01); wilson: statistical Wilson LCB on half A')
ap.add_argument('--real-z', type=float, default=1.28, help='Wilson z-score (1.28=90%%, 1.645=95%% one-sided)')
ap.add_argument('--real-lcb', type=float, default=0.84, help='minimum Wilson lower confidence bound on half A')
ap.add_argument('--real-emp', type=float, default=0.93, help='minimum empirical precision on half A when wrongs exist')
ap.add_argument('--real-min-n', type=int, default=10, help='minimum half-A count at >=t before tolerating any wrong')
o = ap.parse_args()
train.SPLIT_WORK[0] = o.work or train.default_work()
lab = train.label_ids()
meta, views, hdr = model_io.read_model(o.model_in)
thr0 = float(meta.get('min_confidence', 0.8))
z = train.load_data(o.data, lab)
sp = train.split_of(z['clip'])
y = z['y'].astype(int)
view = z['det'][:, 7].astype(int)
recs = {}          # class -> [(p, right)]
for v, vm in views.items():
    m = np.flatnonzero((sp == 1) & (view == v) & (y >= 0))
    ids = [c['id'] for c in vm['classes']]
    for a in range(0, len(m), 1000):
        idx = m[a:a + 1000]
        Xf = z['X'][idx].astype(np.float64)
        if 'Q' in z:
            Xf = np.concatenate([Xf, z['Q'][idx].astype(np.float64) / 127.0], axis=1)
        P = model_io.forward(vm, Xf)
        for pr, t in zip(P, y[idx]):
            c = ids[pr.argmax()]
            if c != 'none':
                recs.setdefault(c, []).append((float(pr.max()), c == lab[t]))
merged = {c['id']: c['merged_into'] for c in meta['classes'] if c.get('merged_into')}
native_wrong = {}
real_recs = {}     # class -> [(p, ok)] on half A (scored rows + single-service false tracks)
for r in csv.DictReader(open(o.native), delimiter='\t'):
    # (only rows eval_real scored - on air in their window; tables before 2026-11-21 have no 'scored' column)
    if r['group'] != o.real_group or r.get('error') or r.get('scored', 'True') != 'True' or r['detected'] != 'True' or zlib.crc32(r['id'].encode()) % 2:
        continue
    top, p = r['top1'], float(r['p1'] or 0)
    if not top or top == 'none' or r['class'] not in lab:
        continue
    # (the table's own verdict when it has one: a row with several classes - one channel, two systems)
    is_wrong = (r['ok1'] == 'False') if r.get('ok1') in ('True', 'False') else (top != merged.get(r['class'], r['class']))
    real_recs.setdefault(top, []).append((p, not is_wrong))
    if is_wrong:
        native_wrong[top] = max(native_wrong.get(top, 0.0), p)
# ... and the false labels there: drawn tracks at no identified signal (eval_real's false_tracks)
for r in csv.DictReader(open(o.native), delimiter='\t'):
    if r['group'] != o.real_group or zlib.crc32(r['id'].encode()) % 2 or not r.get('false_tracks'):
        continue
    if r.get('site', 'busy' if r['id'].startswith('mixed/') else 'single') != 'single':
        continue    # a busy site's capture (its unidentified channels are mostly real transmitters) or an IM-dominated one
    if o.real_group == 'confirmed' and (r['id'].startswith('mixed/') or float(r.get('rate') or 0) >= 2e6):
        continue    # wideband public captures (e.g. 2.4-2.5 MS/s trunked sites with <5 expect rows) hold real unlabelled channels
    for f in r['false_tracks'].split(';'):
        c, pr = f.split(':')[:2]
        pr = float(pr)
        real_recs.setdefault(c, []).append((pr, False))
        native_wrong[c] = max(native_wrong.get(c, 0.0), pr)
out = {}
for c, lst in sorted(recs.items()):
    lst.sort()
    ps = np.array([p for p, _ in lst])
    ok = np.array([k for _, k in lst], float)
    t = None
    for cand in np.linspace(thr0, 0.99, int(round((0.99 - thr0) / 0.01)) + 1):
        s = ps >= cand
        if s.sum() >= 5 and ok[s].mean() >= o.prec:
            t = float(cand)
            break
    if t is None:
        t = 1.01 if len(lst) >= 5 else thr0
    if c in native_wrong:
        if o.real_mode == 'strict':
            t = max(t, min(1.01, native_wrong[c] + 0.01))
        elif t <= 0.99:
            rlst = real_recs.get(c, [])
            t_real = 1.01
            for cand in np.linspace(t, 0.99, int(round((0.99 - t) / 0.01)) + 1):
                sub = [rok for rp, rok in rlst if rp >= cand]
                k_r, n_r = sum(sub), len(sub)
                if k_r == n_r or (n_r >= o.real_min_n and (k_r / n_r) >= o.real_emp and wilson_lcb(k_r, n_r, o.real_z) >= o.real_lcb):
                    t_real = float(cand)
                    break
            t = max(t, t_real)
    if t > thr0 + 1e-9:
        out[c] = round(t, 3)
    print('%-11s val shown %5d, precision at min_confidence %.2f%s -> min_p %s' % (
        c, len(lst), ok[ps >= thr0].mean() if np.any(ps >= thr0) else float('nan'),
        ' (native A wrong at %.2f)' % native_wrong[c] if c in native_wrong else '', out.get(c, '-')))
# the class table as classes.json has it now (its RF ranges, generic flags, bands - the
# model file carries them: format 3), plus the thresholds
from bank import load_classes  # noqa: E402
meta['classes'] = [dict(c) for c in load_classes()]
meta['bands'] = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'classes.json'))).get('bands', [])
for c in meta['classes']:
    if c['id'] in out:
        c['min_p'] = out[c['id']]
    else:
        c.pop('min_p', None)
meta['thresholds'] = {'rule': 'per class: the lowest p >= min_confidence with >= %.0f %% right among the synthetic val labels of '
                              'the class, adjusted on half A of the %s rows (%s); '
                              '1.01 = never sure' % (100 * o.prec, 'own native' if o.real_group == 'native' else 'decoder-confirmed public', o.real_mode),
                      'real_group': o.real_group, 'real_mode': o.real_mode, 'real_half': 'crc32(entry id) even'}
model_io.write_model(o.model_out, meta, views, model_io.layout_from_tool(train.TOOL))
print('-> %s: %d classes with their own min_p' % (o.model_out, len(out)))
