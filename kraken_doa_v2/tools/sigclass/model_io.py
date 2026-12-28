"""sigclass.model reader / writer and a numpy forward pass (numpy only).

The binary format is the one src/sigclass/model.cpp loads (documented there):
a header with the feature layout's version, hash and dimension (the C++ core
refuses a model whose layout differs from its own), an opaque JSON metadata
block, then one MLP per view (input standardisation, Linear + ReLU layers,
a linear output layer, softmax with a temperature), then a CRC-32
(zlib's) of everything before it. Format 2 adds an optional per-view
convolutional front end over a sequence slice of the features (the symbol
sequence): "conv": {"off", "S", "C", "W" (K, C, L), "b" (K,), "pools" (1 =
max, 2 = max + mean), "pmean", "pstd" (pools x K)}; the MLP then reads the
standardised features without the slice, followed by the standardised
pooled outputs (all the maxima, then the means). Format 3 adds the RF
plausibility table (from meta["classes"][i]["rf_hz"] / ["generic"] and
meta["bands"] at write time - classes.json's): rf_mask() applies it as
model.cpp does. Formats 1 and 2 still read (no table). Format 4 (2026-11-22)
allows an ensemble per view: {"members": [vm, vm, ...]} (each a view dict as
below, all with the same classes; at most MEMBERS_MAX) is written as one
entry per member, read back the same way, and forward() averages the
members' probabilities - as model.cpp does.

    layout = layout_from_tool("tools/build/sigclass_tool")   # or json.loads(...)
    views = {
        0: {"classes": [{"id": "nfm", "name": "NFM voice"}, ...],
            "mean": mean_D, "std": std_D, "temperature": 1.0,
            "layers": [{"W": W1, "b": b1, "act": "relu"}, ..., {"W": Wn, "b": bn, "act": "none"}]},
        ...                                  # views 0..3; a missing view = no model for it
    }
    write_model("sigclass.model", {"classes_version": 3, ...}, views, layout)
    meta, views, header = read_model("sigclass.model")
    probs = forward(views[0], X)             # X: (n, D) -> (n, classes)

W has shape (out, in) (row-major, as stored), b (out,). A std of 0 (a
constant feature) is fine: the C++ side then ignores that feature; forward()
does the same.
"""
import json
import struct
import subprocess
import zlib

import numpy as np

MAGIC = b"KSIGCLS\0"
FORMAT_VERSION = 3          # what write_model writes by default (4 for ensemble, 5 for z_clip/quant/LN/SiLU/residual)
NUM_VIEWS = 4
MEMBERS_MAX = 16
_ACT = {"none": 0, "linear": 0, "relu": 1, "silu": 2, 0: 0, 1: 1, 2: 2}
_ACT_NAME = {0: "none", 1: "relu", 2: "silu"}
FLAG_INT8 = 1 << 0
FLAG_FP16 = 1 << 1
FLAG_PRE_LN = 1 << 2
FLAG_PRE_SILU = 1 << 3
FLAG_POST_LN = 1 << 4
FLAG_RESIDUAL = 1 << 5


def _needs_fmt5(vm):
    if float(vm.get("z_clip", 0.0)) > 0.0 or vm.get("ood"):
        return True
    for L in vm.get("layers", []):
        if _ACT[L.get("act", "none")] > 1:
            return True
        if L.get("quant") in ("int8", "fp16") or L.get("pre_ln") or L.get("pre_silu") or L.get("post_ln") or L.get("res_back"):
            return True
    return False


def crc32(data):
    """the trailer: CRC-32 (zlib's, IEEE 802.3) of every byte before it"""
    return zlib.crc32(bytes(data)) & 0xFFFFFFFF


def layout_from_tool(tool):
    """the feature layout of a built sigclass_tool (dict with hash, version, dim, groups)"""
    out = subprocess.run([tool, "layout"], check=True, capture_output=True, text=True).stdout
    return json.loads(out)


def _layout_triplet(layout):
    h = layout["hash"]
    h = int(h, 16) if isinstance(h, str) else int(h)
    return int(layout["version"]), h, int(layout["dim"])


def _views_items(views):
    if isinstance(views, dict):
        items = sorted((int(k), v) for k, v in views.items())
    else:
        items = sorted((int(v["view"]), v) for v in views)
    for v, _ in items:
        if not 0 <= v < NUM_VIEWS:
            raise ValueError(f"view {v} out of range")
    if len({v for v, _ in items}) != len(items):
        raise ValueError("a view appears twice")
    return items


def _class_pair(c):
    if isinstance(c, dict):
        return str(c.get("id", "")), str(c.get("name", c.get("id", "")))
    if isinstance(c, (list, tuple)):
        return str(c[0]), str(c[1] if len(c) > 1 else c[0])
    return str(c), str(c)


def write_model(path, meta, views, layout=None, fmt=FORMAT_VERSION):
    """meta: JSON-serialisable (or a JSON string); views: {view: {...}} or a
    list of dicts with "view"; layout: the tool's layout JSON (dict) or None
    to take meta["layout"]."""
    if layout is None:
        if not isinstance(meta, dict) or "layout" not in meta:
            raise ValueError("no layout given (pass layout_from_tool(...) or meta['layout'])")
        layout = meta["layout"]
    lv, lh, dim = _layout_triplet(layout)
    meta_b = (meta if isinstance(meta, str) else json.dumps(meta, separators=(",", ":"))).encode("utf-8")
    out = bytearray()
    out += MAGIC
    items = _views_items(views)
    ens = any('members' in vm for _, vm in items)
    entries = []
    for v, vm in items:
        mem = vm['members'] if 'members' in vm else [vm]
        if not 1 <= len(mem) <= MEMBERS_MAX:
            raise ValueError(f"view {v}: 1 .. {MEMBERS_MAX} members")
        c0 = [_class_pair(c) for c in mem[0]['classes']]
        for m in mem[1:]:
            if [_class_pair(c) for c in m['classes']] != c0:
                raise ValueError(f"view {v}: the members have different classes")
        entries += [(v, m) for m in mem]
    need5 = any(_needs_fmt5(m) for _, m in entries)
    if need5 and fmt == FORMAT_VERSION:
        fmt = 5
    elif ens and fmt == FORMAT_VERSION:
        fmt = 4
    if fmt not in (1, 2, 3, 4, 5):
        raise ValueError("format 1 - 5")
    if ens and fmt < 4:
        raise ValueError("an ensemble view needs format 4 or 5")
    if need5 and fmt < 5:
        raise ValueError("z_clip / quantization / LN / SiLU / residual needs format 5")
    out += struct.pack("<IIQI", fmt, lv, lh, dim)
    out += struct.pack("<I", len(meta_b)) + meta_b
    out += struct.pack("<I", len(entries))
    for v, vm in entries:
        classes = [_class_pair(c) for c in vm["classes"]]
        temp = float(vm.get("temperature", 1.0))
        if not 1e-3 <= temp <= 1e3:   # the C++ loader's bounds (model.cpp TEMP_MIN / TEMP_MAX)
            raise ValueError("temperature must be 1e-3 .. 1e3")
        out += struct.pack("<IIf", v, len(classes), temp)
        for cid, name in classes:
            for s in (cid, name):
                b = s.encode("utf-8")
                if len(b) > 65535:
                    raise ValueError("class id / name too long")
                out += struct.pack("<H", len(b)) + b
        mean = np.asarray(vm["mean"], np.float32).reshape(-1)
        std = np.asarray(vm["std"], np.float32).reshape(-1)
        if mean.size != dim or std.size != dim:
            raise ValueError(f"view {v}: mean / std must have {dim} values")
        out += mean.astype("<f4").tobytes() + std.astype("<f4").tobytes()
        cv = vm.get("conv")
        sk = vm.get("skip")          # {"off", "S", "C"}: the sequence slice not read (format 2, front end 2)
        prev = dim
        if sk and not cv and fmt >= 2:
            off, S, C = int(sk["off"]), int(sk["S"]), int(sk["C"])
            if off + C * S > dim or C * S >= dim:
                raise ValueError(f"view {v}: bad sequence slice")
            out += struct.pack("<IIII", 2, off, S, C)
            prev = dim - C * S
        elif cv and fmt >= 2:
            Wc = np.asarray(cv["W"], np.float32)
            K, C, L = Wc.shape
            off, S, pools = int(cv["off"]), int(cv["S"]), int(cv.get("pools", 1))
            if C != int(cv["C"]) or off + C * S > dim or L > S or pools not in (1, 2):
                raise ValueError(f"view {v}: bad front end shape")
            bc = np.asarray(cv["b"], np.float32).reshape(-1)
            pm = np.asarray(cv["pmean"], np.float32).reshape(-1)
            ps = np.asarray(cv["pstd"], np.float32).reshape(-1)
            if bc.size != K or pm.size != pools * K or ps.size != pools * K:
                raise ValueError(f"view {v}: bad front end vectors")
            out += struct.pack("<IIIIIII", 1, off, S, C, K, L, pools)
            out += Wc.astype("<f4").tobytes() + bc.astype("<f4").tobytes() + pm.astype("<f4").tobytes() + ps.astype("<f4").tobytes()
            prev = dim - C * S + pools * K
        elif fmt >= 2:
            out += struct.pack("<I", 0)
        if (cv or sk) and fmt < 2:
            raise ValueError("a front end needs format 2")
        if fmt >= 5:
            z_clip = float(vm.get("z_clip", 0.0))
            if not (np.isfinite(z_clip) and z_clip >= 0.0):
                raise ValueError(f"view {v}: bad z_clip {z_clip}")
            out += struct.pack("<f", z_clip)
        layers = vm["layers"]
        out += struct.pack("<I", len(layers))
        saved_dims = [prev]
        for i, L in enumerate(layers):
            W = np.asarray(L["W"], np.float32)
            b = np.asarray(L["b"], np.float32).reshape(-1)
            act = _ACT[L.get("act", "relu" if i + 1 < len(layers) else "none")]
            if W.ndim != 2 or W.shape[1] != prev or b.size != W.shape[0]:
                raise ValueError(f"view {v} layer {i}: W {W.shape}, b {b.shape}, input {prev}")
            if not (np.all(np.isfinite(W)) and np.all(np.isfinite(b))):
                raise ValueError(f"view {v} layer {i}: non-finite weights")
            quant = L.get("quant")
            flags = 0
            if quant == "int8":
                flags |= FLAG_INT8
            elif quant == "fp16":
                flags |= FLAG_FP16
            if L.get("pre_ln"):
                flags |= FLAG_PRE_LN
            if L.get("pre_silu"):
                flags |= FLAG_PRE_SILU
            if L.get("post_ln"):
                flags |= FLAG_POST_LN
            if L.get("res_back"):
                flags |= FLAG_RESIDUAL
            if fmt >= 5:
                out += struct.pack("<IIII", W.shape[1], W.shape[0], act, flags)
            else:
                out += struct.pack("<III", W.shape[1], W.shape[0], act)
            if flags & FLAG_PRE_LN:
                pg = np.asarray(L["pre_ln"][0], np.float32).reshape(-1)
                pb = np.asarray(L["pre_ln"][1], np.float32).reshape(-1)
                if pg.size != prev or pb.size != prev:
                    raise ValueError(f"view {v} layer {i}: bad pre_ln shape")
                out += pg.astype("<f4").tobytes() + pb.astype("<f4").tobytes()
            if flags & FLAG_INT8:
                scale = np.maximum(np.max(np.abs(W), axis=1), 1e-12) / 127.0
                wq = np.clip(np.rint(W / scale[:, None]), -127, 127).astype(np.int8)
                out += scale.astype("<f4").tobytes() + wq.tobytes()
            elif flags & FLAG_FP16:
                out += W.astype("<f2").tobytes()
            else:
                out += W.astype("<f4").tobytes()
            out += b.astype("<f4").tobytes()
            if flags & FLAG_POST_LN:
                pg = np.asarray(L["post_ln"][0], np.float32).reshape(-1)
                pb = np.asarray(L["post_ln"][1], np.float32).reshape(-1)
                if pg.size != W.shape[0] or pb.size != W.shape[0]:
                    raise ValueError(f"view {v} layer {i}: bad post_ln shape")
                out += pg.astype("<f4").tobytes() + pb.astype("<f4").tobytes()
            if flags & FLAG_RESIDUAL:
                rb = int(L["res_back"])
                if not (1 <= rb <= len(saved_dims)) or saved_dims[-rb] != W.shape[0]:
                    raise ValueError(f"view {v} layer {i}: bad res_back {rb}")
                out += struct.pack("<I", rb)
            prev = W.shape[0]
            saved_dims.append(prev)
        if prev != len(classes) or _ACT[layers[-1].get("act", "none")] != 0:
            raise ValueError(f"view {v}: the last layer must be linear with one output per class")
    if fmt >= 3:
        out += rf_block(meta if isinstance(meta, dict) else json.loads(meta))
    if fmt >= 5:
        ood_entries = []
        # collect optional penultimate diagonal Mahalanobis prototype tables per (view, member)
        mem_idx = {}
        for v, vm in entries:
            mi = mem_idx.get(v, 0)
            mem_idx[v] = mi + 1
            od = vm.get("ood")
            if od:
                inv_var = np.asarray(od["inv_var"], np.float32).reshape(-1)
                mu = np.asarray(od["mu"], np.float32)
                if mu.ndim != 2 or mu.shape[1] != inv_var.size or mu.shape[0] == 0:
                    raise ValueError(f"view {v}: bad ood prototype shape")
                ood_entries.append((int(v), int(mi), inv_var, mu))
        if ood_entries:
            out += b"OOD1" + struct.pack("<I", len(ood_entries))
            for v, mi, inv_var, mu in ood_entries:
                K, H = mu.shape
                out += struct.pack("<IIII", v, mi, K, H)
                out += inv_var.astype("<f4").tobytes() + mu.astype("<f2").tobytes()
    out += struct.pack("<I", crc32(out))
    with open(path, "wb") as f:
        f.write(out)


def _id_bytes(s):
    b = str(s).encode("utf-8")
    if len(b) > 256:
        raise ValueError("RF class id too long")
    return struct.pack("<H", len(b)) + b


def rf_block(meta):
    """the format-3 RF table from the metadata's classes (rf_hz, generic) and bands"""
    cls = [c for c in meta.get("classes", []) if isinstance(c, dict) and (c.get("rf_hz") or c.get("generic"))]
    out = bytearray(struct.pack("<I", len(cls)))
    for c in cls:
        rg = c.get("rf_hz") or []
        out += _id_bytes(c["id"]) + struct.pack("<BI", 1 if c.get("generic") else 0, len(rg))
        for lo, hi in rg:
            if not (0 <= float(lo) < float(hi)):
                raise ValueError("bad rf_hz range of %s" % c["id"])
            out += struct.pack("<dd", float(lo), float(hi))
    bands = meta.get("bands") or []
    out += struct.pack("<I", len(bands))
    for b in bands:
        if not (0 <= float(b["lo"]) < float(b["hi"])):
            raise ValueError("bad band")
        out += struct.pack("<ddI", float(b["lo"]), float(b["hi"]), len(b["only"]))
        for i in b["only"]:
            out += _id_bytes(i)
    return bytes(out)


def rf_mask(rf, vm, lo, hi, P):
    """model.cpp's RF mask for one view: rf = header["rf"] ({"classes": {id: (generic, ranges)},
    "bands": [(lo, hi, {ids})]}); P (n, C) masked and renormalised in place-like (returns new)"""
    P = np.array(P, np.float64, copy=True)
    if not rf:
        return P
    ids = [c["id"] for c in vm["classes"]]
    f = 0.5 * (lo + hi)
    ok = np.ones(len(ids), bool)
    gen = np.zeros(len(ids), bool)
    for k, i in enumerate(ids):
        g, rg = rf["classes"].get(i, (False, []))
        gen[k] = g
        if g:
            continue
        if rg and not any(a <= hi and lo <= b for a, b in rg):
            ok[k] = False
        for a, b, only in rf["bands"]:
            if a <= f <= b and i not in only:
                ok[k] = False
    out = []
    for p in P:
        s = p[ok].sum()
        m = ok
        if not s > 0:
            m = gen
            s = p[m].sum()
            if not s > 0:
                out.append(p)
                continue
        out.append(np.where(m, p / s, 0.0))
    return np.array(out)


def read_model(path):
    """-> (meta, views, header); meta is parsed JSON (the raw string if it is not JSON),
    views {view: {"classes": [{"id", "name"}], "mean", "std", "temperature", "layers"}},
    header {"format", "layout_version", "layout_hash" (hex str), "dim"}"""
    data = open(path, "rb").read()
    if len(data) < 40 or data[:8] != MAGIC:
        raise ValueError("not a sigclass model")
    (chk,) = struct.unpack("<I", data[-4:])
    if chk != crc32(data[:-4]):
        raise ValueError("checksum mismatch")
    p = 8
    fv, lv, lh, dim = struct.unpack_from("<IIQI", data, p)
    p += 20
    if fv not in (1, 2, 3, 4, 5):
        raise ValueError(f"format version {fv}")
    (ml,) = struct.unpack_from("<I", data, p)
    p += 4
    meta_s = data[p:p + ml].decode("utf-8")
    p += ml
    try:
        meta = json.loads(meta_s)
    except ValueError:
        meta = meta_s
    (nv,) = struct.unpack_from("<I", data, p)
    p += 4
    views = {}
    for _ in range(nv):
        v, C, temp = struct.unpack_from("<IIf", data, p)
        p += 12
        classes = []
        for _c in range(C):
            pair = []
            for _s in range(2):
                (n,) = struct.unpack_from("<H", data, p)
                p += 2
                pair.append(data[p:p + n].decode("utf-8"))
                p += n
            classes.append({"id": pair[0], "name": pair[1]})
        mean = np.frombuffer(data, "<f4", dim, p).copy()
        p += 4 * dim
        std = np.frombuffer(data, "<f4", dim, p).copy()
        p += 4 * dim
        conv = skip = None
        if fv >= 2:
            (fe,) = struct.unpack_from("<I", data, p)
            p += 4
            if fe == 2:
                off, S, C = struct.unpack_from("<III", data, p)
                p += 12
                skip = {"off": off, "S": S, "C": C}
            if fe == 1:
                off, S, C, K, L, pools = struct.unpack_from("<IIIIII", data, p)
                p += 24
                Wc = np.frombuffer(data, "<f4", K * C * L, p).reshape(K, C, L).copy()
                p += 4 * K * C * L
                bc = np.frombuffer(data, "<f4", K, p).copy()
                p += 4 * K
                pm = np.frombuffer(data, "<f4", pools * K, p).copy()
                p += 4 * pools * K
                ps = np.frombuffer(data, "<f4", pools * K, p).copy()
                p += 4 * pools * K
                conv = {"off": off, "S": S, "C": C, "W": Wc, "b": bc, "pools": pools, "pmean": pm, "pstd": ps}
        z_clip = 0.0
        if fv >= 5:
            (z_clip,) = struct.unpack_from("<f", data, p)
            p += 4
        (nl,) = struct.unpack_from("<I", data, p)
        p += 4
        layers = []
        for _l in range(nl):
            if fv >= 5:
                fin, fout, act, flags = struct.unpack_from("<IIII", data, p)
                p += 16
            else:
                fin, fout, act = struct.unpack_from("<III", data, p)
                p += 12
                flags = 0
            Ldict = {"act": _ACT_NAME[act]}
            if flags & FLAG_PRE_LN:
                pg = np.frombuffer(data, "<f4", fin, p).copy(); p += 4 * fin
                pb = np.frombuffer(data, "<f4", fin, p).copy(); p += 4 * fin
                Ldict["pre_ln"] = (pg, pb)
            if flags & FLAG_PRE_SILU:
                Ldict["pre_silu"] = True
            if flags & FLAG_INT8:
                sc = np.frombuffer(data, "<f4", fout, p).copy(); p += 4 * fout
                wq = np.frombuffer(data, "<i1", fin * fout, p).reshape(fout, fin).copy(); p += fin * fout
                W = wq.astype(np.float32) * sc[:, None]
                Ldict["quant"] = "int8"
            elif flags & FLAG_FP16:
                W = np.frombuffer(data, "<f2", fin * fout, p).reshape(fout, fin).astype(np.float32).copy()
                p += 2 * fin * fout
                Ldict["quant"] = "fp16"
            else:
                W = np.frombuffer(data, "<f4", fin * fout, p).reshape(fout, fin).copy()
                p += 4 * fin * fout
            b = np.frombuffer(data, "<f4", fout, p).copy()
            p += 4 * fout
            Ldict["W"] = W
            Ldict["b"] = b
            if flags & FLAG_POST_LN:
                pg = np.frombuffer(data, "<f4", fout, p).copy(); p += 4 * fout
                pb = np.frombuffer(data, "<f4", fout, p).copy(); p += 4 * fout
                Ldict["post_ln"] = (pg, pb)
            if flags & FLAG_RESIDUAL:
                (rb,) = struct.unpack_from("<I", data, p); p += 4
                Ldict["res_back"] = int(rb)
            layers.append(Ldict)
        vd = {"classes": classes, "mean": mean, "std": std, "temperature": temp, "layers": layers}
        if z_clip > 0.0:
            vd["z_clip"] = float(z_clip)
        if conv:
            vd["conv"] = conv
        if skip:
            vd["skip"] = skip
        if v in views:
            # format 4: another member of this view's ensemble
            if fv < 4:
                raise ValueError(f"view {v} twice")
            if "members" not in views[v]:
                views[v] = {"members": [views[v]], "classes": views[v]["classes"]}
            if [c["id"] for c in classes] != [c["id"] for c in views[v]["classes"]]:
                raise ValueError(f"view {v}: members with different classes")
            views[v]["members"].append(vd)
        else:
            views[v] = vd
    rf = None
    if fv >= 3:
        rf = {"classes": {}, "bands": []}
        (ne,) = struct.unpack_from("<I", data, p)
        p += 4
        for _ in range(ne):
            (n,) = struct.unpack_from("<H", data, p)
            p += 2
            cid = data[p:p + n].decode("utf-8")
            p += n
            g, nr = struct.unpack_from("<BI", data, p)
            p += 5
            rg = [struct.unpack_from("<dd", data, p + 16 * k) for k in range(nr)]
            p += 16 * nr
            rf["classes"][cid] = (bool(g & 1), rg)
        (nb,) = struct.unpack_from("<I", data, p)
        p += 4
        for _ in range(nb):
            lo, hi, no = struct.unpack_from("<ddI", data, p)
            p += 20
            only = set()
            for _k in range(no):
                (n,) = struct.unpack_from("<H", data, p)
                p += 2
                only.add(data[p:p + n].decode("utf-8"))
                p += n
            rf["bands"].append((lo, hi, only))
    if fv >= 5 and p < len(data) - 4:
        tag = data[p:p + 4]; p += 4
        if tag != b"OOD1":
            raise ValueError(f"unknown trailing block {tag!r}")
        (ne,) = struct.unpack_from("<I", data, p); p += 4
        for _ in range(ne):
            v, mi, K, H = struct.unpack_from("<IIII", data, p); p += 16
            inv_var = np.frombuffer(data, "<f4", H, p).copy(); p += 4 * H
            mu = np.frombuffer(data, "<f2", K * H, p).astype(np.float32).reshape(K, H); p += 2 * K * H
            target = views[v]["members"][mi] if "members" in views[v] else views[v]
            target["ood"] = {"inv_var": inv_var, "mu": mu}
    if p != len(data) - 4:
        raise ValueError("trailing bytes")
    header = {"format": fv, "layout_version": lv, "layout_hash": f"{lh:016x}", "dim": dim, "rf": rf}
    return meta, views, header


def conv_pool(cv, seq):
    """the front end: seq (n, C, S) -> pooled (n, pools x K) before standardisation"""
    W = np.asarray(cv["W"], np.float64)
    K, C, L = W.shape
    S = seq.shape[2]
    T = S - L + 1
    # im2col: (n, T, C x L)
    idx = np.arange(T)[:, None] + np.arange(L)[None, :]
    cols = seq[:, :, idx]                              # (n, C, T, L)
    cols = cols.transpose(0, 2, 1, 3).reshape(seq.shape[0], T, C * L)
    y = cols @ W.reshape(K, C * L).T + np.asarray(cv["b"], np.float64)
    y = np.maximum(y, 0.0)
    out = [y.max(axis=1)]
    if int(cv.get("pools", 1)) == 2:
        out.append(y.mean(axis=1))
    return np.concatenate(out, axis=1)


def mlp_input(vm, X):
    """the standardised MLP input of one view (with the front end's pooled outputs)"""
    X = np.atleast_2d(np.asarray(X, np.float64))
    X = np.where(np.isfinite(X), X, 0.0)
    std = np.asarray(vm["std"], np.float64)
    inv = np.where(np.abs(std) > 1e-12, 1.0 / np.where(std == 0, 1.0, std), 0.0)
    a = (X - np.asarray(vm["mean"], np.float64)) * inv
    cv = vm.get("conv")
    sk = vm.get("skip")
    if sk and not cv:
        off, S, C = int(sk["off"]), int(sk["S"]), int(sk["C"])
        keep = np.ones(X.shape[1], bool)
        keep[off:off + C * S] = False
        a = a[:, keep]
    if cv:
        off, S, C = int(cv["off"]), int(cv["S"]), int(cv["C"])
        seq = np.clip(X[:, off:off + C * S], -16, 16).reshape(-1, C, S)
        keep = np.ones(X.shape[1], bool)
        keep[off:off + C * S] = False
        ps = np.asarray(cv["pstd"], np.float64)
        pinv = np.where(np.abs(ps) > 1e-12, 1.0 / np.where(ps == 0, 1.0, ps), 0.0)
        pooled = (conv_pool(cv, seq) - np.asarray(cv["pmean"], np.float64)) * pinv
        a = np.concatenate([a[:, keep], pooled], axis=1)
    return a


def _ln_np(a, g, b):
    m = a.mean(axis=1, keepdims=True)
    v = np.mean((a - m) ** 2, axis=1, keepdims=True)
    return (a - m) / np.sqrt(v + 1e-5) * np.asarray(g, np.float64) + np.asarray(b, np.float64)


def _act_np(a, act):
    if act == 1:
        return np.maximum(a, 0.0)
    if act == 2:
        return a / (1.0 + np.exp(-np.clip(a, -40.0, 40.0)))
    return a


def forward(vm, X):
    """numpy forward pass of one view's model: X (n, D) or (D,) -> probabilities (an
    ensemble view - format 4/5 - the mean of its members')"""
    if "members" in vm:
        return np.mean([forward(m, X) for m in vm["members"]], axis=0)
    a = mlp_input(vm, X)
    zc = float(vm.get("z_clip", 0.0))
    if zc > 0.0:
        a = np.clip(a, -zc, zc)
    saved = [a]
    for L in vm["layers"]:
        x = a
        if L.get("pre_ln"):
            x = _ln_np(x, L["pre_ln"][0], L["pre_ln"][1])
        if L.get("pre_silu"):
            x = _act_np(x, 2)
        a = x @ np.asarray(L["W"], np.float64).T + np.asarray(L["b"], np.float64)
        if L.get("post_ln"):
            a = _ln_np(a, L["post_ln"][0], L["post_ln"][1])
        a = _act_np(a, _ACT[L.get("act", "none")])
        if L.get("res_back"):
            a = a + saved[-int(L["res_back"])]
        saved.append(a)
    a = np.where(np.isfinite(a), a, 0.0)
    a = np.clip(a / float(vm.get("temperature", 1.0)), -1e4, 1e4)   # as model.cpp (LOGIT_MAX)
    a -= a.max(axis=1, keepdims=True)
    e = np.exp(a)
    return e / e.sum(axis=1, keepdims=True)


def forward_penult(vm, X):
    """Return (penultimate_h [n, H], probs [n, C]) for one network (non-ensemble)."""
    a = mlp_input(vm, X)
    zc = float(vm.get("z_clip", 0.0))
    if zc > 0.0:
        a = np.clip(a, -zc, zc)
    saved = [a]
    penult = None
    layers = vm["layers"]
    for li, L in enumerate(layers):
        x = a
        if L.get("pre_ln"):
            x = _ln_np(x, L["pre_ln"][0], L["pre_ln"][1])
        if L.get("pre_silu"):
            x = _act_np(x, 2)
        if li + 1 == len(layers):
            penult = x.copy()
        a = x @ np.asarray(L["W"], np.float64).T + np.asarray(L["b"], np.float64)
        if L.get("post_ln"):
            a = _ln_np(a, L["post_ln"][0], L["post_ln"][1])
        a = _act_np(a, _ACT[L.get("act", "none")])
        if L.get("res_back"):
            a = a + saved[-int(L["res_back"])]
        saved.append(a)
    a = np.where(np.isfinite(a), a, 0.0)
    a = np.clip(a / float(vm.get("temperature", 1.0)), -1e4, 1e4)
    a -= a.max(axis=1, keepdims=True)
    e = np.exp(a)
    return penult.astype(np.float32), e / e.sum(axis=1, keepdims=True)


def fit_ood_diag(vm, X, min_prob=0.70, min_count=15, var_floor=1e-3):
    """Fit per-class penultimate diagonal Mahalanobis prototypes on synthetic samples X (n, D).
    Excludes generic sink classes (none, unk_*) so OOD signals stay far from known prototypes."""
    H, P = forward_penult(vm, X)
    cids = [_class_pair(c)[0] for c in vm["classes"]]
    pred = P.argmax(axis=1)
    mus, resids = [], []
    for ci, cid in enumerate(cids):
        if cid == "none" or cid.startswith("unk_"):
            continue
        m = (pred == ci) & (P[:, ci] >= min_prob)
        if int(m.sum()) < min_count:
            continue
        mu = H[m].mean(axis=0)
        mus.append(mu)
        resids.append(H[m] - mu)
    if not mus:
        return None
    R = np.concatenate(resids, axis=0)
    var = np.maximum((R ** 2).mean(axis=0), var_floor).astype(np.float32)
    return {"inv_var": (1.0 / var).astype(np.float32), "mu": np.stack(mus, axis=0).astype(np.float32)}


def ood_distance(vm, X):
    """Python reference for C++ Model::predict() penultimate diagonal Mahalanobis distance."""
    if "members" in vm:
        return np.mean([ood_distance(m, X) for m in vm["members"]], axis=0)
    od = vm.get("ood")
    if not od:
        return np.zeros(np.atleast_2d(X).shape[0], dtype=np.float32)
    H, _ = forward_penult(vm, X)
    mu = np.asarray(od["mu"], np.float32)
    iv = np.asarray(od["inv_var"], np.float32)
    diff = H[:, None, :] - mu[None, :, :]
    d2 = ((diff ** 2) * iv[None, None, :]).mean(axis=2).min(axis=1)
    return np.sqrt(np.maximum(d2, 0.0)).astype(np.float32)
