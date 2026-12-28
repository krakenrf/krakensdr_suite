# Synthetic .osm.pbf writer for the importer's tests.
# Written from the PBF format description: 4-byte BE length, BlobHeader, Blob;
# OSMHeader first, then OSMData PrimitiveBlocks.
#
# write(path, nodes, ways, rels, **opts)
#   nodes: [(id, lat_deg, lon_deg, {tags})]  ways: [(id, [refs], {tags})]
#   rels:  [(id, [(type 'n'|'w'|'r', ref, role)], {tags})]
#   opts: sorted_flag (header says Sort.Type_then_ID), order ('sorted' | 'reverse' |
#         'shuffle' | 'relfirst' | 'mixed'), dense (dense or plain nodes), per_block,
#         compress ('zlib' | 'raw'), timestamp, granularity, seed
import random
import struct
import zlib


def varint(v):
    out = bytearray()
    v &= (1 << 64) - 1
    while v >= 0x80:
        out.append((v & 0x7F) | 0x80)
        v >>= 7
    out.append(v)
    return bytes(out)


def zz(v):
    return (v << 1) ^ (v >> 63) if v >= 0 else ((-v) << 1) - 1


def key(f, w):
    return varint((f << 3) | w)


def fld_varint(f, v):
    return key(f, 0) + varint(v)


def fld_bytes(f, b):
    return key(f, 2) + varint(len(b)) + b


def packed(f, vals):
    return fld_bytes(f, b"".join(varint(v) for v in vals))


class Strings:
    def __init__(self):
        self.idx = {"": 0}
        self.lst = [""]

    def get(self, s):
        if s not in self.idx:
            self.idx[s] = len(self.lst)
            self.lst.append(s)
        return self.idx[s]

    def table(self):
        return b"".join(fld_bytes(1, s.encode("utf-8")) for s in self.lst)


def block(kind_items, gran=100, lat_off=0, lon_off=0, dense=True):
    """kind_items: list of (kind, items) groups in one block"""
    st = Strings()
    groups = []
    for kind, items in kind_items:
        g = b""
        if kind == "n":
            if dense:
                ids, lats, lons, kv = [], [], [], []
                pi = pla = plo = 0
                for (i, lat, lon, tags) in items:
                    la = round((round(lat * 1e9) - lat_off) / gran)
                    lo = round((round(lon * 1e9) - lon_off) / gran)
                    ids.append(zz(i - pi)); lats.append(zz(la - pla)); lons.append(zz(lo - plo))
                    pi, pla, plo = i, la, lo
                    for k, v in tags.items():
                        kv += [st.get(k), st.get(v)]
                    kv.append(0)
                d = packed(1, ids) + packed(8, lats) + packed(9, lons)
                if any(t for (_, _, _, t) in items):
                    d += packed(10, kv)
                g = fld_bytes(2, d)
            else:
                for (i, lat, lon, tags) in items:
                    la = round((round(lat * 1e9) - lat_off) / gran)
                    lo = round((round(lon * 1e9) - lon_off) / gran)
                    m = fld_varint(1, zz(i))
                    if tags:
                        m += packed(2, [st.get(k) for k in tags]) + packed(3, [st.get(v) for v in tags.values()])
                    m += fld_varint(8, zz(la)) + fld_varint(9, zz(lo))
                    g += fld_bytes(1, m)
        elif kind == "w":
            for (i, refs, tags) in items:
                m = fld_varint(1, i)
                if tags:
                    m += packed(2, [st.get(k) for k in tags]) + packed(3, [st.get(v) for v in tags.values()])
                d, p = [], 0
                for r in refs:
                    d.append(zz(r - p)); p = r
                m += packed(8, d)
                g += fld_bytes(3, m)
        elif kind == "r":
            for (i, members, tags) in items:
                m = fld_varint(1, i)
                if tags:
                    m += packed(2, [st.get(k) for k in tags]) + packed(3, [st.get(v) for v in tags.values()])
                roles = [st.get(role) for (_, _, role) in members]
                d, p = [], 0
                for (_, ref, _) in members:
                    d.append(zz(ref - p)); p = ref
                types = [{"n": 0, "w": 1, "r": 2}[t] for (t, _, _) in members]
                m += packed(8, roles) + packed(9, d) + packed(10, types)
                g += fld_bytes(4, m)
        groups.append(g)
    out = fld_bytes(1, st.table())
    for g in groups:
        out += fld_bytes(2, g)
    if gran != 100:
        out += fld_varint(17, gran)
    if lat_off:
        out += fld_varint(19, lat_off)
    if lon_off:
        out += fld_varint(20, lon_off)
    return out


def blob(typ, raw, compress="zlib"):
    if compress == "zlib":
        b = fld_varint(2, len(raw)) + fld_bytes(3, zlib.compress(raw, 6))
    elif compress == "raw":
        b = fld_bytes(1, raw)
    else:
        b = fld_varint(2, len(raw)) + fld_bytes({"lzma": 4, "bzip2": 5, "lz4": 6, "zstd": 7}[compress], raw)
    h = fld_bytes(1, typ.encode()) + fld_varint(3, len(b))
    return struct.pack(">I", len(h)) + h + b


def header(sorted_flag=True, timestamp=0, required=("OsmSchema-V0.6", "DenseNodes")):
    m = b""
    for r in required:
        m += fld_bytes(4, r.encode())
    if sorted_flag:
        m += fld_bytes(5, b"Sort.Type_then_ID")
    m += fld_bytes(16, b"mkpbf")
    if timestamp:
        m += fld_varint(32, timestamp)
    return m


def chunks(lst, n):
    return [lst[i:i + n] for i in range(0, len(lst), n)] or []


def build(nodes, ways, rels, sorted_flag=True, order="sorted", dense=True, per_block=4,
          compress="zlib", timestamp=1797456078, gran=100, seed=1, required=("OsmSchema-V0.6", "DenseNodes")):
    rnd = random.Random(seed)
    nodes = sorted(nodes, key=lambda x: x[0])
    ways = sorted(ways, key=lambda x: x[0])
    rels = sorted(rels, key=lambda x: x[0])
    if order in ("shuffle", "reverse"):
        nodes, ways, rels = list(nodes), list(ways), list(rels)
        if order == "shuffle":
            rnd.shuffle(nodes); rnd.shuffle(ways); rnd.shuffle(rels)
        else:
            nodes.reverse(); ways.reverse(); rels.reverse()
    nb = [[("n", c)] for c in chunks(nodes, per_block)]
    wb = [[("w", c)] for c in chunks(ways, per_block)]
    rb = [[("r", c)] for c in chunks(rels, per_block)]
    if order == "sorted":
        blocks = nb + wb + rb
    elif order == "reverse":
        blocks = rb + wb + nb
    elif order == "relfirst":
        blocks = rb + wb + nb
    elif order == "shuffle":
        blocks = nb + wb + rb
        rnd.shuffle(blocks)
    elif order == "mixed":   # every block holds a little of each kind
        blocks = []
        k = max(len(nb), len(wb), len(rb))
        for i in range(k):
            b = []
            if i < len(nb): b += nb[i]
            if i < len(wb): b += wb[i]
            if i < len(rb): b += rb[i]
            blocks.append(b)
    else:
        raise ValueError(order)
    out = blob("OSMHeader", header(sorted_flag, timestamp, required), compress if compress in ("zlib", "raw") else "zlib")
    for b in blocks:
        out += blob("OSMData", block(b, gran=gran, dense=dense), compress)
    return out


def write(path, nodes, ways, rels, **kw):
    data = build(nodes, ways, rels, **kw)
    with open(path, "wb") as f:
        f.write(data)
    return len(data)
