"""Small input files the suite builds itself: SigMF archives, an OSM extract,
JSON. Everything is a function of its arguments (no clock, no random)."""
import json
import struct
import zlib


# --- tar ---------------------------------------------------------------------
def member(name, body=b'', type_=b'0', size=None, octal=None):
    """One ustar member; size: what the header claims; octal: the raw 12 byte field."""
    h = bytearray(512)
    n = name.encode() if isinstance(name, str) else name
    h[0:min(len(n), 100)] = n[:100]
    h[100:108] = b'0000644\0'
    h[108:116] = h[116:124] = b'0000000\0'
    h[124:136] = octal if octal is not None else b'%011o\0' % (len(body) if size is None else size)
    h[136:148] = b'00000000001\0'
    h[148:156] = b' ' * 8
    h[156:157] = type_
    h[257:265] = b'ustar\x0000'
    h[148:156] = b'%06o\0 ' % sum(h)
    return bytes(h) + body + bytes(-len(body) % 512)


def pax(**kv):
    out = b''
    for k, v in kv.items():
        rec = b' %s=%s\n' % (k.encode(), str(v).encode())
        n = len(rec) + 1
        while len(str(n)) + len(rec) != n:
            n = len(str(n)) + len(rec)
        out += str(n).encode() + rec
    return member('PaxHeaders/x', out, b'x')


END = bytes(1024)


def meta(**extra):
    g = {'core:datatype': 'cu8', 'core:sample_rate': 2400000, 'core:version': '1.2.0', 'core:num_channels': 1}
    caps = extra.pop('captures', [{'core:sample_start': 0, 'core:frequency': 433.92e6, 'core:datetime': '2026-01-02T03:04:05Z'}])
    g.update(extra)
    return json.dumps({'global': g, 'captures': caps, 'annotations': []}).encode()


def archive(name='rec', channels=1, samples=4096, collection=None, **extra):
    out = b''
    if channels > 1 or collection is not None:
        c = {'core:version': '1.2.0', 'core:streams': [{'name': 'ch%d' % i, 'hash': '0'} for i in range(channels)]}
        c.update(collection or {})
        out += member('%s/%s.sigmf-collection' % (name, name), json.dumps({'collection': c}).encode())
    for i in range(channels):
        x = dict(extra)
        if channels > 1:
            x['spatial:channel_index'] = i
        out += member('%s/ch%d.sigmf-meta' % (name, i), meta(**x))
        out += member('%s/ch%d.sigmf-data' % (name, i), b'\x80' * samples)
    return out + END


# --- OSM PBF -----------------------------------------------------------------
def uv(v):
    v &= (1 << 64) - 1
    o = b''
    while v >= 0x80:
        o += bytes([v & 0x7f | 0x80])
        v >>= 7
    return o + bytes([v])


def sv(v):
    return uv((v << 1) ^ (v >> 63))


def ld(field, body):
    return uv(field << 3 | 2) + uv(len(body)) + body


def vi(field, v):
    return uv(field << 3) + uv(v)


def blob(kind, raw, deflate=True):
    b = (vi(2, len(raw)) + ld(3, zlib.compress(raw))) if deflate else ld(1, raw)
    h = ld(1, kind) + vi(3, len(b))
    return struct.pack('>I', len(h)) + h + b


def pbf(deflate=True):
    """A 6 x 6 grid of streets with a restriction, a barrier and a ferry."""
    strs = [b'']

    def s(t):
        t = t.encode()
        if t not in strs:
            strs.append(t)
        return strs.index(t)

    n = 6
    ids, lats, lons, kvs = b'', b'', b'', b''
    pi = pla = plo = 0
    for i in range(n * n):
        la, lo = -368500000 + (i // n) * 9000, 1747600000 + (i % n) * 11000
        la, lo = la // 1, lo // 1
        ids += sv(i + 1 - pi)
        lats += sv(la - pla)
        lons += sv(lo - plo)
        pi, pla, plo = i + 1, la, lo
        if i == 7:
            kvs += uv(s('barrier')) + uv(s('bollard'))
        if i == 14:
            kvs += uv(s('highway')) + uv(s('traffic_signals'))
        if i == 20:
            kvs += uv(s('highway')) + uv(s('motorway_junction')) + uv(s('ref')) + uv(s('12A'))
        kvs += b'\0'
    dense = ld(2, ld(1, ids) + ld(8, lats) + ld(9, lons) + ld(10, kvs))
    ways, wid = b'', 100
    for k in range(n):
        for refs in ([k * n + j + 1 for j in range(n)], [j * n + k + 1 for j in range(n)]):
            tags = [('highway', 'motorway' if k == 1 else 'residential'), ('name', 'Street %d' % wid), ('maxspeed', '50')]
            if k == 3:
                tags += [('oneway', 'yes'), ('ref', 'SH %d' % k)]
            if k == 5:
                tags = [('route', 'ferry'), ('name', 'Ferry %d' % wid)]
            r, p = b'', 0
            for x in refs:
                r += sv(x - p)
                p = x
            ways += ld(3, vi(1, wid) + ld(2, b''.join(uv(s(a)) for a, _ in tags)) + ld(3, b''.join(uv(s(b)) for _, b in tags)) + ld(8, r))
            wid += 1
    mem = [(100, 1, 'from'), (1, 0, 'via'), (101, 1, 'to')]
    ids, p = b'', 0
    for m, _, _ in mem:
        ids += sv(m - p)
        p = m
    rel = ld(4, vi(1, 900) + ld(2, uv(s('type')) + uv(s('restriction'))) + ld(3, uv(s('restriction')) + uv(s('no_left_turn'))) +
             ld(8, b''.join(uv(s(r)) for _, _, r in mem)) + ld(9, ids) + ld(10, b''.join(uv(t) for _, t, _ in mem)))
    table = b''.join(ld(1, t) for t in strs)

    def block(*groups):
        return ld(1, table) + b''.join(ld(2, g) for g in groups)

    head = ld(4, b'OsmSchema-V0.6') + ld(4, b'DenseNodes') + ld(5, b'Sort.Type_then_ID') + ld(16, b'kt') + vi(32, 1760000000)
    return blob(b'OSMHeader', head, deflate) + blob(b'OSMData', block(dense), deflate) + blob(b'OSMData', block(ways), deflate) + \
        blob(b'OSMData', block(rel), deflate)


JSONS = [
    b'{"command":"set","value":[1,-2.5e3,true,false,null,"a\\u00e9\\n\\"b\\"",{"x":{"y":[]}}],"name":"\\ud83d\\ude00","lat":-41.25}',
    b'[[[[[[[[[[]]]]]]]]]]', b'{"a":1,"a":2,"name":"","lat":1e-300}', b'  {"a" : "\\\\" , "b\\"": 3 }  ', '{"name":"\u6f22\u5b57"}'.encode(),
]

CATALOG = (b'{"type":"FeatureCollection","features":['
           b'{"type":"Feature","properties":{"id":"nz","name":"New Zealand<br />(all)","parent":"oceania","urls":{"pbf":"https://kt.test/nz-latest.osm.pbf"}},'
           b'"geometry":{"type":"MultiPolygon","coordinates":[[[[174.5,-36.8],[179.9,-36.8],[-179.9,-38.5],[174.5,-38.5],[174.5,-36.8]]]]}},'
           b'{"type":"Feature","properties":{"id":"nz/north","name":"North","urls":{"pbf":"https://kt.test/n.osm.pbf"}},'
           b'"geometry":{"type":"Polygon","coordinates":[[[174,-36],[175,-36],[175,-37],[174,-36]]]}}]}')
