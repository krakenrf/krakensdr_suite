#!/usr/bin/env python3
"""GPU multi-teacher OOF distillation into C++-compatible Format 3/4/5 students.

Trains three diverse clip-grouped 3-fold out-of-fold teachers per view strictly on the
synthetic training split (sp == 0; zero real recordings):
  A. LightGBM (LGBMClassifier) on the 1,086 DSP features
  B. GPU Deep Residual MLP (LayerNorm + SiLU + Residual blocks) on the 1,086 DSP features
  C. GPU Hybrid Conv1D(Q) + ResNet(X) teacher fusing the 2,048-dim quantized sequence Q with X

Blends their temperature-calibrated OOF distributions (weights fitted on synthetic val NLL),
then distills the teacher blend into C++-compatible models exported via model_io.py:
  - Format 5 (--student resnet256, default): Pre-LN SiLU ResNet-MLP (width=256, depth=2)
    with input z-score clamping (--z-clip 10) and per-row int8 weights (~2.27 MB).
  - Format 3/4 (--student mlp): pure-ReLU MLP students (single_384, ens3_192, ens3_384).

Requires PyTorch (CUDA recommended) and LightGBM in addition to numpy + scipy + scikit-learn
(keep train.py for pure numpy + scipy training).

Usage:
  python3 distill.py --work DIR --data W1.npz,W2.npz,... --test WT.npz --out-dir OUT
"""
import argparse
import json
import os
import sys
import time
import zlib

import lightgbm as lgb
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F
from scipy.optimize import minimize

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, '..', '..'))
TOOL = os.environ.get('KRAKEN_SIGCLASS_TOOL') or os.path.join(REPO, 'tools', 'build', 'sigclass_tool')
sys.path.insert(0, HERE)
import model_io  # noqa: E402
import train  # noqa: E402


# ---------- Teachers & Students ----------

class ResBlock(nn.Module):
    def __init__(self, dim, drop=0.25):
        super().__init__()
        self.norm = nn.LayerNorm(dim)
        self.fc1 = nn.Linear(dim, dim)
        self.fc2 = nn.Linear(dim, dim)
        self.drop = nn.Dropout(drop)

    def forward(self, x):
        h = self.fc1(F.silu(self.norm(x)))
        h = self.drop(F.silu(h))
        h = self.drop(self.fc2(h))
        return x + h


class TeacherResNet(nn.Module):
    def __init__(self, d_in, n_cls, width=768, depth=3, drop=0.30):
        super().__init__()
        self.stem = nn.Sequential(nn.Linear(d_in, width), nn.LayerNorm(width), nn.SiLU(), nn.Dropout(drop * 0.5))
        self.blocks = nn.ModuleList([ResBlock(width, drop) for _ in range(depth)])
        self.head = nn.Sequential(nn.LayerNorm(width), nn.SiLU(), nn.Linear(width, n_cls))

    def forward(self, x):
        h = self.stem(x)
        for b in self.blocks:
            h = b(h)
        return self.head(h)


class TeacherHybridQ(nn.Module):
    """Fuses Conv1D over the 2 x 1024 quantized sequence Q with the 1,086 DSP features X."""
    def __init__(self, d_in, n_cls, width=640, drop=0.30):
        super().__init__()
        self.qconv = nn.Sequential(
            nn.Conv1d(2, 32, kernel_size=15, stride=2, padding=7),
            nn.BatchNorm1d(32), nn.SiLU(),
            nn.Conv1d(32, 64, kernel_size=9, stride=2, padding=4),
            nn.BatchNorm1d(64), nn.SiLU(),
            nn.Conv1d(64, 96, kernel_size=5, stride=2, padding=2),
            nn.BatchNorm1d(96), nn.SiLU(),
        )
        self.stem = nn.Sequential(nn.Linear(d_in + 192, width), nn.LayerNorm(width), nn.SiLU(), nn.Dropout(drop * 0.5))
        self.b1 = ResBlock(width, drop)
        self.b2 = ResBlock(width, drop)
        self.head = nn.Sequential(nn.LayerNorm(width), nn.SiLU(), nn.Linear(width, n_cls))

    def forward(self, x, q):
        h = self.qconv(q)
        qp = torch.cat([h.amax(dim=2), h.mean(dim=2)], dim=1)
        z = self.stem(torch.cat([x, qp], dim=1))
        z = self.b2(self.b1(z))
        return self.head(z)


class StudentMLP(nn.Module):
    """Exact pure-ReLU MLP matching C++ model.cpp Format 3/4."""
    def __init__(self, d_in, hidden, n_cls, drop=0.20):
        super().__init__()
        dims = [d_in] + list(hidden) + [n_cls]
        self.fcs = nn.ModuleList([nn.Linear(dims[i], dims[i + 1]) for i in range(len(dims) - 1)])
        self.drop = drop

    def forward(self, x):
        h = x
        for i, fc in enumerate(self.fcs):
            h = fc(h)
            if i + 1 < len(self.fcs):
                h = F.relu(h)
                if self.training and self.drop > 0:
                    h = F.dropout(h, p=self.drop, training=True)
        return h

    def export_layers(self, quant=None):
        qdict = {'quant': quant} if quant and quant != 'fp32' else {}
        return [{
            'W': fc.weight.detach().cpu().numpy().astype(np.float32),
            'b': fc.bias.detach().cpu().numpy().astype(np.float32),
            'act': 'relu' if i + 1 < len(self.fcs) else 'none',
            **qdict,
        } for i, fc in enumerate(self.fcs)]


class StudentResNet(nn.Module):
    """Pre-LN SiLU Residual MLP matching C++ model.cpp Format 5 1:1."""
    def __init__(self, d_in, n_cls, width=256, depth=2, drop=0.18):
        super().__init__()
        self.stem_fc = nn.Linear(d_in, width)
        self.stem_ln = nn.LayerNorm(width)
        self.stem_drop = nn.Dropout(drop * 0.5)
        self.blocks = nn.ModuleList([ResBlock(width, drop=drop) for _ in range(depth)])
        self.head_ln = nn.LayerNorm(width)
        self.head_fc = nn.Linear(width, n_cls)

    def forward(self, x):
        h = self.stem_drop(F.silu(self.stem_ln(self.stem_fc(x))))
        for b in self.blocks:
            h = b(h)
        return self.head_fc(F.silu(self.head_ln(h)))

    def export_layers(self, quant=None):
        qdict = {'quant': quant} if quant and quant != 'fp32' else {}
        layers = [{
            'W': self.stem_fc.weight.detach().cpu().numpy().astype(np.float32),
            'b': self.stem_fc.bias.detach().cpu().numpy().astype(np.float32),
            'post_ln': (
                self.stem_ln.weight.detach().cpu().numpy().astype(np.float32),
                self.stem_ln.bias.detach().cpu().numpy().astype(np.float32),
            ),
            'act': 'silu',
            **qdict,
        }]
        for blk in self.blocks:
            layers.append({
                'W': blk.fc1.weight.detach().cpu().numpy().astype(np.float32),
                'b': blk.fc1.bias.detach().cpu().numpy().astype(np.float32),
                'pre_ln': (
                    blk.norm.weight.detach().cpu().numpy().astype(np.float32),
                    blk.norm.bias.detach().cpu().numpy().astype(np.float32),
                ),
                'pre_silu': True,
                'act': 'silu',
                **qdict,
            })
            layers.append({
                'W': blk.fc2.weight.detach().cpu().numpy().astype(np.float32),
                'b': blk.fc2.bias.detach().cpu().numpy().astype(np.float32),
                'act': 'none',
                'res_back': 2,
                **qdict,
            })
        layers.append({
            'W': self.head_fc.weight.detach().cpu().numpy().astype(np.float32),
            'b': self.head_fc.bias.detach().cpu().numpy().astype(np.float32),
            'pre_ln': (
                self.head_ln.weight.detach().cpu().numpy().astype(np.float32),
                self.head_ln.bias.detach().cpu().numpy().astype(np.float32),
            ),
            'pre_silu': True,
            'act': 'none',
            **qdict,
        })
        return layers


# ---------- Math / Training Helpers ----------

def softmax_np(logits, T=1.0):
    z = logits / T
    z -= z.max(axis=1, keepdims=True)
    e = np.exp(z)
    return e / e.sum(axis=1, keepdims=True)


def nll_np(probs, y):
    return float(-np.mean(np.log(np.clip(probs[np.arange(len(y)), y], 1e-12, 1.0))))


def fit_temp_np(logits, y):
    def f(lt):
        return nll_np(softmax_np(logits, float(np.exp(lt[0]))), y)
    r = minimize(f, [0.0], method='Nelder-Mead')
    return float(np.clip(np.exp(r.x[0]), 0.25, 4.0))


def fit_blend_weights(probs_list, y):
    K = len(probs_list)
    def f(u):
        w = np.exp(u - np.max(u))
        w /= w.sum()
        p = sum(w[i] * probs_list[i] for i in range(K))
        return nll_np(p, y)
    r = minimize(f, np.zeros(K), method='Nelder-Mead')
    w = np.exp(r.x - np.max(r.x))
    return (w / w.sum()).tolist()


def predict_torch(model, device, X, Q=None, bs=2048):
    model.eval()
    outs = []
    with torch.no_grad():
        for i in range(0, len(X), bs):
            xb = torch.from_numpy(X[i:i + bs]).to(device, non_blocking=True)
            if Q is not None:
                qb = torch.from_numpy((Q[i:i + bs].astype(np.float32) / 127.0).reshape(-1, 2, 1024)).to(device, non_blocking=True)
                lo = model(xb, qb)
            else:
                lo = model(xb)
            outs.append(lo.cpu().numpy())
    n_out = model.head_fc.out_features if hasattr(model, 'head_fc') else (
        model.head[-1].out_features if hasattr(model, 'head') else model.fcs[-1].out_features
    )
    return np.concatenate(outs, axis=0) if outs else np.zeros((0, n_out), np.float32)


def train_torch_teacher(Xtr, ytr, wtr, Xva, yva, C, view_idx, seed, device, Qtr=None, Qva=None, epochs=32, bs=512, lr=1.5e-3):
    torch.manual_seed(seed)
    np.random.seed(seed)
    use_q = Qtr is not None
    model = TeacherHybridQ(Xtr.shape[1], C, width=640, drop=0.30).to(device) if use_q else \
            TeacherResNet(Xtr.shape[1], C, width=768, depth=3, drop=0.30).to(device)
    opt = torch.optim.AdamW(model.parameters(), lr=lr, weight_decay=2e-2)
    n = len(Xtr)
    w_mean = float(wtr.mean())
    in_drop = 0.04 if view_idx == 3 else 0.10
    in_noise = 0.04 if view_idx == 3 else 0.06
    mixup_a = 0.0 if view_idx == 3 else 0.15
    best_sc, best_sd = -1e9, None
    swa_sd, swa_n = None, 0
    swa_start = int(epochs * 0.72)

    Xtr_c = np.clip(Xtr, -10.0, 10.0)
    Xva_c = np.clip(Xva, -10.0, 10.0)
    rng = np.random.default_rng(seed)

    for ep in range(epochs):
        cur_lr = lr * (ep + 1) / 3 if ep < 3 else lr * 0.5 * (1 + np.cos(np.pi * (ep - 3) / max(epochs - 3, 1))) + 1e-5
        for pg in opt.param_groups:
            pg['lr'] = cur_lr
        model.train()
        perm = rng.permutation(n)
        for s in range(0, n, bs):
            idx = perm[s:s + bs]
            if len(idx) < 16 and n >= bs:
                continue
            xb = torch.from_numpy(Xtr_c[idx]).to(device)
            yb = torch.from_numpy(ytr[idx]).long().to(device)
            wb = torch.from_numpy(wtr[idx] / (w_mean * len(idx))).to(device)
            qb = torch.from_numpy((Qtr[idx].astype(np.float32) / 127.0).reshape(-1, 2, 1024)).to(device) if use_q else None

            if mixup_a > 0 and rng.random() < 0.45:
                lam = float(rng.beta(mixup_a, mixup_a))
                p2 = torch.randperm(len(idx), device=device)
                xb = lam * xb + (1.0 - lam) * xb[p2]
                if qb is not None:
                    qb = lam * qb + (1.0 - lam) * qb[p2]
                yb2, wb2 = yb[p2], wb[p2]
            else:
                lam, yb2, wb2 = 1.0, None, None

            if in_noise > 0:
                xb = xb + torch.randn_like(xb) * in_noise
            if in_drop > 0:
                xb = F.dropout(xb, p=in_drop, training=True)

            opt.zero_grad(set_to_none=True)
            logits = model(xb, qb) if use_q else model(xb)
            logp = F.log_softmax(logits, dim=1)
            sm1 = -logp.mean(dim=1)
            loss1 = 0.98 * (-logp.gather(1, yb[:, None]).squeeze(1)) + 0.02 * sm1
            if yb2 is not None:
                loss2 = 0.98 * (-logp.gather(1, yb2[:, None]).squeeze(1)) + 0.02 * sm1
                loss = (lam * wb * loss1 + (1.0 - lam) * wb2 * loss2).sum()
            else:
                loss = (wb * loss1).sum()
            loss.backward()
            nn.utils.clip_grad_norm_(model.parameters(), 5.0)
            opt.step()

        Lva = predict_torch(model, device, Xva_c, Qva)
        pv = Lva.argmax(1)
        top1 = float(np.mean(pv == yva))
        mrec = float(np.mean([np.mean(pv[yva == c] == c) for c in range(C) if np.any(yva == c)]))
        sc = 0.5 * top1 + 0.5 * mrec - 0.05 * nll_np(softmax_np(Lva), yva)
        if sc > best_sc:
            best_sc = sc
            best_sd = {k: v.detach().cpu().clone() for k, v in model.state_dict().items()}
        if ep >= swa_start:
            sd = {k: v.detach().cpu().float() for k, v in model.state_dict().items()}
            if swa_sd is None:
                swa_sd = sd
            else:
                for k in swa_sd:
                    swa_sd[k] += sd[k]
            swa_n += 1

    model.load_state_dict(best_sd)
    if swa_sd is not None and not use_q:
        avg_sd = {k: (v / swa_n) for k, v in swa_sd.items()}
        model.load_state_dict(avg_sd)
        Lva = predict_torch(model, device, Xva_c, Qva)
        pv = Lva.argmax(1)
        sc_swa = 0.5 * float(np.mean(pv == yva)) + 0.5 * float(np.mean([np.mean(pv[yva == c] == c) for c in range(C) if np.any(yva == c)])) - 0.05 * nll_np(softmax_np(Lva), yva)
        if sc_swa < best_sc:
            model.load_state_dict(best_sd)
    return model


def train_student_kd(Ztr, ytr, wtr, P_kd_tr, Zva, yva, C, hidden, view_idx, seed, device,
                     subgroups, epochs=45, bs=512, lr=1.8e-3, kd_alpha=0.65, kd_T=2.0,
                     arch='mlp', width=256, depth=2, z_clip=0.0):
    torch.manual_seed(seed)
    rng = np.random.default_rng(seed)
    if arch == 'resnet':
        drop = 0.25 if width >= 384 else 0.18
        model = StudentResNet(Ztr.shape[1], C, width=width, depth=depth, drop=drop).to(device)
        wd = 1.5e-2
    else:
        drop = 0.20 if hidden[0] >= 384 else 0.15
        model = StudentMLP(Ztr.shape[1], hidden, C, drop=drop).to(device)
        wd = 1.0e-2
    opt = torch.optim.AdamW(model.parameters(), lr=lr, weight_decay=wd)
    n = len(Ztr)
    w_mean = float(wtr.mean())
    in_drop = 0.03 if view_idx == 3 else 0.06
    in_noise = 0.03 if view_idx == 3 else 0.05
    gdrop = 0.02 if view_idx == 3 else 0.04
    mixup_a = 0.0 if view_idx == 3 else 0.12

    Ztr_c = np.clip(Ztr, -z_clip, z_clip) if z_clip > 0 else Ztr
    Zva_c = np.clip(Zva, -z_clip, z_clip) if z_clip > 0 else Zva

    best_sc, best_sd = -1e9, None
    swa_sd, swa_n = None, 0
    swa_start = int(epochs * 0.75)

    for ep in range(epochs):
        cur_lr = lr * (ep + 1) / 3 if ep < 3 else lr * 0.5 * (1 + np.cos(np.pi * (ep - 3) / max(epochs - 3, 1))) + 1e-5
        for pg in opt.param_groups:
            pg['lr'] = cur_lr
        model.train()
        perm = rng.permutation(n)
        for s in range(0, n, bs):
            idx = perm[s:s + bs]
            if len(idx) < 16 and n >= bs:
                continue
            xb_np = Ztr_c[idx].copy()
            if gdrop > 0 and subgroups:
                for a, b in subgroups:
                    if rng.random() < gdrop:
                        xb_np[rng.random(len(idx)) < 0.5, a:b] = 0.0
            xb = torch.from_numpy(xb_np).to(device)
            yb = torch.from_numpy(ytr[idx]).long().to(device)
            wb = torch.from_numpy(wtr[idx] / (w_mean * len(idx))).to(device)
            kdb = torch.from_numpy(P_kd_tr[idx]).to(device)

            if mixup_a > 0 and rng.random() < 0.45:
                lam = float(rng.beta(mixup_a, mixup_a))
                p2 = torch.randperm(len(idx), device=device)
                xb = lam * xb + (1.0 - lam) * xb[p2]
                kdb = lam * kdb + (1.0 - lam) * kdb[p2]
                yb2, wb2 = yb[p2], wb[p2]
            else:
                lam, yb2, wb2 = 1.0, None, None

            if in_noise > 0:
                xb = xb + torch.randn_like(xb) * in_noise
            if in_drop > 0:
                xb = F.dropout(xb, p=in_drop, training=True)

            opt.zero_grad(set_to_none=True)
            logits = model(xb)
            logp = F.log_softmax(logits, dim=1)
            loss1 = 0.98 * (-logp.gather(1, yb[:, None]).squeeze(1)) + 0.02 * (-logp.mean(dim=1))
            if yb2 is not None:
                loss2 = 0.98 * (-logp.gather(1, yb2[:, None]).squeeze(1)) + 0.02 * (-logp.mean(dim=1))
                ce = (lam * wb * loss1 + (1.0 - lam) * wb2 * loss2).sum()
                w_eff = lam * wb + (1.0 - lam) * wb2
            else:
                ce = (wb * loss1).sum()
                w_eff = wb
            logpt = F.log_softmax(logits / kd_T, dim=1)
            kd_loss = (w_eff * (-torch.sum(kdb * logpt, dim=1))).sum() * (kd_T * kd_T)
            loss = (1.0 - kd_alpha) * ce + kd_alpha * kd_loss
            loss.backward()
            nn.utils.clip_grad_norm_(model.parameters(), 5.0)
            opt.step()

        Lva = predict_torch(model, device, Zva_c)
        pv = Lva.argmax(1)
        top1 = float(np.mean(pv == yva))
        mrec = float(np.mean([np.mean(pv[yva == c] == c) for c in range(C) if np.any(yva == c)]))
        sc = 0.5 * top1 + 0.5 * mrec - 0.05 * nll_np(softmax_np(Lva), yva)
        if sc > best_sc:
            best_sc = sc
            best_sd = {k: v.detach().cpu().clone() for k, v in model.state_dict().items()}
        if ep >= swa_start:
            sd = {k: v.detach().cpu().float() for k, v in model.state_dict().items()}
            if swa_sd is None:
                swa_sd = sd
            else:
                for k in swa_sd:
                    swa_sd[k] += sd[k]
            swa_n += 1

    model.load_state_dict(best_sd)
    if swa_sd is not None:
        avg_sd = {k: (v / swa_n) for k, v in swa_sd.items()}
        model.load_state_dict(avg_sd)
        Lva = predict_torch(model, device, Zva_c)
        pv = Lva.argmax(1)
        sc_swa = 0.5 * float(np.mean(pv == yva)) + 0.5 * float(np.mean([np.mean(pv[yva == c] == c) for c in range(C) if np.any(yva == c)])) - 0.05 * nll_np(softmax_np(Lva), yva)
        if sc_swa < best_sc:
            model.load_state_dict(best_sd)
    return model


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--work', default=train.default_work())
    ap.add_argument('--data', required=True, help='comma-separated training .npz caches')
    ap.add_argument('--test', default='', help='optional disjoint test .npz cache')
    ap.add_argument('--out-dir', required=True, help='output directory for teacher caches and distilled models')
    ap.add_argument('--device', default='auto', choices=['auto', 'cuda', 'cpu'])
    ap.add_argument('--jobs', type=int, default=14, help='LightGBM CPU threads')
    ap.add_argument('--kd-alpha', type=float, default=0.65, help='distillation KL weight (view 3 uses max(alpha, 0.70))')
    ap.add_argument('--kd-temp', type=float, default=2.0, help='distillation temperature')
    ap.add_argument('--student', default='resnet256', choices=['resnet256', 'mlp', 'both'],
                    help='student family: resnet256 (Format 5 Pre-LN SiLU ResNet-256 d=2), mlp (Format 3/4), or both')
    ap.add_argument('--quant', default='int8', choices=['fp32', 'fp16', 'int8'],
                    help='weight storage quantization for Format 5 exports (default: int8)')
    ap.add_argument('--z-clip', type=float, default=10.0,
                    help='input z-score clamp for Format 5 exports (0 = off; default: 10.0)')
    ap.add_argument('--exclude-view-classes', default='1:dmr,p25p1,p25p2,nxdn,ysf,dstar,m17,mpt1327,nfm_voice')
    o = ap.parse_args()

    os.makedirs(o.out_dir, exist_ok=True)
    device = torch.device('cuda' if (o.device == 'cuda' or (o.device == 'auto' and torch.cuda.is_available())) else 'cpu')
    print('Device:', device, torch.cuda.get_device_name(0) if device.type == 'cuda' else 'cpu', flush=True)

    t_all = time.time()
    train.SPLIT_WORK[0] = o.work
    lab = train.label_ids()
    by_id = {c['id']: c for c in train.load_classes()}
    lay = model_io.layout_from_tool(TOOL)
    D_full = int(lay['dim'])
    nseq = sum(int(g['length']) for g in lay['groups'] if g['name'] == 'symseq')
    D = D_full - nseq
    subgroups = train.semantic_subgroups(lay, D)
    excl = {
        0: set(),
        1: set(),
        2: {cid for cid, c in by_id.items() if not c.get('generic') and c.get('bw_hz', 2400000) <= 43200},
        3: {cid for cid, c in by_id.items() if not c.get('generic') and c.get('bw_hz', 2400000) <= 216000},
    }
    for part in o.exclude_view_classes.split(';'):
        if ':' in part:
            vv, cs = part.split(':', 1)
            excl.setdefault(int(vv), set()).update(cs.split(','))

    z = train.load_data(o.data, lab)
    zt = train.load_data(o.test, lab) if o.test else None
    sp = train.split_of(z['clip'])
    spt = train.split_of(zt['clip']) if zt is not None else None
    vw = z['det'][:, 7].astype(int)
    vwt = zt['det'][:, 7].astype(int) if zt is not None else None
    keep = (z['y'] >= 0) & np.isfinite(z['X']).all(axis=1)

    views_res256, views_s384, views_e192, views_e384 = {}, {}, {}, {}
    val_packs = {'res256_d2': [], 'single_384': [], 'ens3_192': [], 'ens3_384': []}
    teacher_summary = {}

    for v in range(4):
        tv0 = time.time()
        mv = keep & (vw == v)
        cnt = np.bincount(z['y'][mv & (sp == 0)], minlength=len(lab))
        cls_v = [c for c in range(len(lab)) if cnt[c] >= 100 and lab[c] not in excl.get(v, ())]
        C = len(cls_v)
        remap = -np.ones(len(lab), int)
        remap[cls_v] = np.arange(C)
        sel = mv & (remap[np.maximum(z['y'], 0)] >= 0)

        m_tr, m_va = sel & (sp == 0), sel & (sp == 1)
        Xtr = np.nan_to_num(z['X'][m_tr].astype(np.float32), nan=0.0, posinf=0.0, neginf=0.0)
        ytr, Qtr, clips_tr = remap[z['y'][m_tr]], z['Q'][m_tr], z['clip'][m_tr]
        Xva = np.nan_to_num(z['X'][m_va].astype(np.float32), nan=0.0, posinf=0.0, neginf=0.0)
        yva, Qva = remap[z['y'][m_va]], z['Q'][m_va]

        if zt is not None:
            m_te = (zt['y'] >= 0) & (vwt == v) & (spt == 2) & (remap[np.maximum(zt['y'], 0)] >= 0)
            Xte = np.nan_to_num(zt['X'][m_te].astype(np.float32), nan=0.0, posinf=0.0, neginf=0.0)
            yte, Qte = remap[zt['y'][m_te]], zt['Q'][m_te]
        else:
            Xte, yte, Qte = Xva[:0], yva[:0], Qva[:0]

        mean = Xtr.mean(axis=0)
        std = Xtr.std(axis=0)
        std = np.where(std < 1e-6, 0.0, np.maximum(std, 0.05))
        for a, b in subgroups:
            std[a:b] *= ((b - a) / 24.0) ** 0.30
        inv = np.where(std > 0, 1.0 / np.where(std > 0, std, 1.0), 0.0).astype(np.float32)
        Ztr, Zva, Zte = ((Xtr - mean) * inv).astype(np.float32), ((Xva - mean) * inv).astype(np.float32), ((Xte - mean) * inv).astype(np.float32)

        cc = np.bincount(ytr, minlength=C).astype(np.float64)
        cw = np.minimum((cc.sum() / np.maximum(cc, 1) / C) ** (0.35 if v == 3 else 0.50), 4.5)
        if lab.index('none') in cls_v:
            ni = cls_v.index(lab.index('none'))
            cw[ni] = min(cw[ni] * 1.2, 4.0) if cc[ni] < 500 else cw[ni] * 1.5
        wtr = cw[ytr].astype(np.float32)

        print('\n================ VIEW %d (%d cls, tr=%d, va=%d, te=%d) ================' % (v, C, len(Xtr), len(Xva), len(Xte)), flush=True)
        folds = np.array([zlib.crc32(str(c).encode()) % 3 for c in clips_tr], dtype=np.int32)
        oof_cache = os.path.join(o.out_dir, 'v%d_teachers.npz' % v)

        if os.path.exists(oof_cache):
            dc = np.load(oof_cache)
            P_oof_lgb, P_va_lgb, P_te_lgb = dc['oof_lgb'], dc['va_lgb'], dc['te_lgb']
            P_oof_res, P_va_res, P_te_res = dc['oof_res'], dc['va_res'], dc['te_res']
            P_oof_hyb, P_va_hyb, P_te_hyb = dc['oof_hyb'], dc['va_hyb'], dc['te_hyb']
        else:
            P_oof_lgb = np.zeros((len(Xtr), C), np.float32)
            P_va_lgb = np.zeros((len(Xva), C), np.float32)
            P_te_lgb = np.zeros((len(Xte), C), np.float32)
            for f in range(3):
                tr_m, ho_m = (folds != f), (folds == f)
                clf = lgb.LGBMClassifier(
                    objective='multiclass', num_class=C, n_estimators=450 if v >= 2 else 350,
                    learning_rate=0.06, num_leaves=15 if v == 3 else 31, min_child_samples=40,
                    subsample=0.8, subsample_freq=1, colsample_bytree=0.22,
                    reg_lambda=5.0, n_jobs=o.jobs, random_state=100 + 10 * v + f, verbose=-1,
                )
                clf.fit(Xtr[tr_m], ytr[tr_m], sample_weight=wtr[tr_m],
                        eval_set=[(Xtr[ho_m], ytr[ho_m])], callbacks=[lgb.early_stopping(30, verbose=False)])
                P_oof_lgb[ho_m] = clf.predict_proba(Xtr[ho_m]).astype(np.float32)
                P_va_lgb += clf.predict_proba(Xva).astype(np.float32) / 3.0
                if len(Xte):
                    P_te_lgb += clf.predict_proba(Xte).astype(np.float32) / 3.0

            L_oof_res = np.zeros((len(Xtr), C), np.float32)
            L_va_res = np.zeros((len(Xva), C), np.float32)
            L_te_res = np.zeros((len(Xte), C), np.float32)
            for f in range(3):
                tr_m, ho_m = (folds != f), (folds == f)
                m_res = train_torch_teacher(Ztr[tr_m], ytr[tr_m], wtr[tr_m], Ztr[ho_m], ytr[ho_m], C, v, 200 + 10 * v + f,
                                            device, epochs=40 if v >= 2 else 30, bs=256 if v == 3 else 512)
                L_oof_res[ho_m] = predict_torch(m_res, device, np.clip(Ztr[ho_m], -10, 10))
                L_va_res += predict_torch(m_res, device, np.clip(Zva, -10, 10)) / 3.0
                if len(Xte):
                    L_te_res += predict_torch(m_res, device, np.clip(Zte, -10, 10)) / 3.0
            T_res = fit_temp_np(L_va_res, yva)
            P_oof_res, P_va_res = softmax_np(L_oof_res, T_res).astype(np.float32), softmax_np(L_va_res, T_res).astype(np.float32)
            P_te_res = softmax_np(L_te_res, T_res).astype(np.float32) if len(Xte) else np.zeros((0, C), np.float32)

            L_oof_hyb = np.zeros((len(Xtr), C), np.float32)
            L_va_hyb = np.zeros((len(Xva), C), np.float32)
            L_te_hyb = np.zeros((len(Xte), C), np.float32)
            for f in range(3):
                tr_m, ho_m = (folds != f), (folds == f)
                m_hyb = train_torch_teacher(Ztr[tr_m], ytr[tr_m], wtr[tr_m], Ztr[ho_m], ytr[ho_m], C, v, 300 + 10 * v + f,
                                            device, Qtr=Qtr[tr_m], Qva=Qtr[ho_m], epochs=34 if v >= 2 else 26, bs=256 if v == 3 else 512)
                L_oof_hyb[ho_m] = predict_torch(m_hyb, device, np.clip(Ztr[ho_m], -10, 10), Qtr[ho_m])
                L_va_hyb += predict_torch(m_hyb, device, np.clip(Zva, -10, 10), Qva) / 3.0
                if len(Xte):
                    L_te_hyb += predict_torch(m_hyb, device, np.clip(Zte, -10, 10), Qte) / 3.0
            T_hyb = fit_temp_np(L_va_hyb, yva)
            P_oof_hyb, P_va_hyb = softmax_np(L_oof_hyb, T_hyb).astype(np.float32), softmax_np(L_va_hyb, T_hyb).astype(np.float32)
            P_te_hyb = softmax_np(L_te_hyb, T_hyb).astype(np.float32) if len(Xte) else np.zeros((0, C), np.float32)

            np.savez(oof_cache, oof_lgb=P_oof_lgb, va_lgb=P_va_lgb, te_lgb=P_te_lgb,
                     oof_res=P_oof_res, va_res=P_va_res, te_res=P_te_res,
                     oof_hyb=P_oof_hyb, va_hyb=P_va_hyb, te_hyb=P_te_hyb)

        L_va_lgb = np.log(np.clip(P_va_lgb, 1e-6, 1.0))
        T_lgb = fit_temp_np(L_va_lgb, yva)
        P_va_lgb_c = softmax_np(L_va_lgb, T_lgb)
        P_oof_lgb_c = softmax_np(np.log(np.clip(P_oof_lgb, 1e-6, 1.0)), T_lgb)
        w_blend = fit_blend_weights([P_va_lgb_c, P_va_res, P_va_hyb], yva)
        P_va_ens = w_blend[0] * P_va_lgb_c + w_blend[1] * P_va_res + w_blend[2] * P_va_hyb
        P_oof_ens = w_blend[0] * P_oof_lgb_c + w_blend[1] * P_oof_res + w_blend[2] * P_oof_hyb
        print('  [TEACHER BLEND w=%s] val=%.4f (nll=%.3f)' % ([round(x, 2) for x in w_blend], np.mean(P_va_ens.argmax(1) == yva), nll_np(P_va_ens, yva)), flush=True)
        teacher_summary[v] = {'w': [round(x, 3) for x in w_blend], 'val_ens': float(np.mean(P_va_ens.argmax(1) == yva))}

        P_kd_tr = softmax_np(np.log(np.clip(P_oof_ens, 1e-6, 1.0)), o.kd_temp).astype(np.float32)
        cls_meta = [{'id': lab[c], 'name': by_id[lab[c]]['name']} for c in cls_v]
        mean_f = np.concatenate([mean.astype(np.float32), np.zeros(nseq, np.float32)])
        std_f = np.concatenate([std.astype(np.float32), np.zeros(nseq, np.float32)])
        bs_st = 256 if v == 3 else 512
        ep_st = 55 if v == 3 else 45
        kd_a = max(o.kd_alpha, 0.70) if v == 3 else o.kd_alpha

        def make_member(hidden, seed, arch='mlp', width=256, depth=2, quant='fp32', z_clip=0.0):
            lr_st = 1.6e-3 if arch == 'resnet' else 1.8e-3
            st = train_student_kd(Ztr, ytr, wtr, P_kd_tr, Zva, yva, C, hidden, v, seed, device, subgroups,
                                  epochs=ep_st, bs=bs_st, lr=lr_st, kd_alpha=kd_a, kd_T=o.kd_temp,
                                  arch=arch, width=width, depth=depth, z_clip=z_clip)
            Zva_ev = np.clip(Zva, -z_clip, z_clip) if z_clip > 0 else Zva
            Lva = predict_torch(st, device, Zva_ev)
            T = fit_temp_np(Lva, yva)
            db = train.fit_logit_bias(Lva, yva, T, reg=0.05)
            layers = st.export_layers(quant=quant)
            layers[-1]['b'] = (layers[-1]['b'] + db).astype(np.float32)
            Pva = softmax_np(Lva + db, T)
            vm = {'classes': cls_meta, 'mean': mean_f, 'std': std_f, 'temperature': float(T), 'layers': layers}
            if z_clip > 0.0:
                vm['z_clip'] = float(z_clip)
            if nseq:
                vm['skip'] = {'off': D, 'S': nseq // 2, 'C': 2}
            if arch == 'resnet':
                X_ood = np.concatenate([Xva, np.zeros((len(Xva), nseq), np.float32)], axis=1) if nseq else Xva
                od = model_io.fit_ood_diag(vm, X_ood)
                if od is not None:
                    vm['ood'] = od
            return vm, Pva

        parts_log = []
        if o.student in ('resnet256', 'both'):
            mr256, pvar256 = make_member((256, 256), 700 + 10 * v + 1, arch='resnet', width=256, depth=2,
                                         quant=o.quant, z_clip=o.z_clip)
            views_res256[v] = mr256
            val_packs['res256_d2'].append((cls_v, pvar256, yva))
            parts_log.append('res256=%.4f' % np.mean(pvar256.argmax(1) == yva))
        if o.student in ('mlp', 'both'):
            m384, pva384 = zip(*(make_member((384, 192), 500 + 10 * v + s) for s in (1, 2, 3)))
            m192, pva192 = zip(*(make_member((192, 96), 600 + 10 * v + s) for s in (1, 2, 3)))
            views_s384[v] = m384[0]
            views_e384[v] = {'members': list(m384), 'classes': cls_meta}
            views_e192[v] = {'members': list(m192), 'classes': cls_meta}
            val_packs['single_384'].append((cls_v, pva384[0], yva))
            val_packs['ens3_384'].append((cls_v, np.mean(pva384, axis=0), yva))
            val_packs['ens3_192'].append((cls_v, np.mean(pva192, axis=0), yva))
            parts_log.append('s384=%.4f  e192=%.4f  e384=%.4f' % (
                np.mean(pva384[0].argmax(1) == yva), np.mean(np.mean(pva192, axis=0).argmax(1) == yva),
                np.mean(np.mean(pva384, axis=0).argmax(1) == yva)))
        print('  [Students] %s  (%.1fs)' % ('  '.join(parts_log), time.time() - tv0), flush=True)

    none_i = lab.index('none')
    cl_raw = json.load(open(os.path.join(HERE, 'classes.json')))
    exports = []
    if o.student in ('resnet256', 'both'):
        exports.append(('res256_d2', views_res256, 'distill_res256_d2_%s.model' % o.quant))
    if o.student in ('mlp', 'both'):
        exports += [
            ('single_384', views_s384, 'distill_single_384.model'),
            ('ens3_192',   views_e192, 'distill_ens3_192.model'),
            ('ens3_384',   views_e384, 'distill_ens3_384.model'),
        ]
    for tag, views_d, fname in exports:
        allp, allok = [], []
        for cls_v, Pva, yva in val_packs[tag]:
            ids = np.array(cls_v)
            pred = ids[Pva.argmax(1)]
            shown = pred != none_i
            allp.append(Pva.max(1)[shown])
            allok.append((pred == ids[yva])[shown])
        allp, allok = np.concatenate(allp), np.concatenate(allok)
        thr = 0.0
        for t in np.linspace(0.0, 0.99, 100):
            s_ = allp >= t
            if s_.sum() and allok[s_].mean() >= 0.95:
                thr = float(t)
                break
        meta = {
            'created': time.strftime('%Y-%m-%d %H:%M'),
            'classes': [dict(c) for c in cl_raw['classes']],
            'bands': cl_raw.get('bands', []),
            'min_confidence': round(thr, 3),
            'distill': {'teachers': ['LightGBM', 'GPU_ResNetMLP', 'GPU_HybridConvQ'], 'summary': teacher_summary},
        }
        outp = os.path.join(o.out_dir, fname)
        model_io.write_model(outp, meta, views_d, lay)
        print('Wrote %s (%.2f MB): min_confidence=%.2f' % (outp, os.path.getsize(outp) / 1e6, thr), flush=True)
    print('Done in %.1f s' % (time.time() - t_all), flush=True)


if __name__ == '__main__':
    main()
