#!/usr/bin/env python3
"""Read a DoA recording archive (bearing_archive/<day>.bha) without kraken_doa.

kraken_doa moves the oldest part of its DoA recording (bearing_history.sqlite)
into these files when the store reaches its size limit (docs/dev/bearing-history.md,
"Archive format"). An archive is an SQLite file of zlib-deflated blocks; this
tool needs only the Python standard library (sqlite3, zlib).

  bh_archive.py info <file.bha>                     what it holds (days, tracks, rows)
  bh_archive.py csv <file.bha> <out.csv> [track]    the DoA rows as the legacy CSV (DOA_value.html lines)
  bh_archive.py sqlite <file.bha> <out.sqlite> [track]   ... as the legacy SQLite log (entries + meta)

The legacy formats are the KrakenSDR Android app's and the receiver's own DoA
log files: the page's replay (File mode) opens them. Every field is the
archive's; the CSV's spectrum values are the receiver's export's (u / 255 x
max) - a value can differ from the receiver's own CSV in the last printed
digit where the receiver's floating point rounds differently. The per-second
history and the per-minute histograms (tables 1 and 3) are not written: they
have no legacy format.
"""
import sqlite3
import struct
import sys
import zlib

NB = 360
NONE = -(2 ** 31)


class Reader:
    def __init__(self, b):
        self.b, self.p = b, 0

    def u8(self):
        if self.p >= len(self.b):
            raise ValueError('short block')
        v = self.b[self.p]
        self.p += 1
        return v

    def uv(self):
        v, s = 0, 0
        while True:
            c = self.u8()
            v |= (c & 0x7F) << s
            if not c & 0x80:
                return v
            s += 7
            if s > 63:
                raise ValueError('bad varint')

    def sv(self):
        u = self.uv()
        return (u >> 1) ^ -(u & 1)

    def raw(self, n):
        if self.p + n > len(self.b):
            raise ValueError('short block')
        v = self.b[self.p:self.p + n]
        self.p += n
        return v


def ints(r, n, delta):
    """an integer column: a presence flag (0 none null, 1 bitmap, 2 all null), zigzag varints (raw or deltas)"""
    f = r.u8()
    out = [NONE] * n
    if f == 2:
        return out
    bits = r.raw((n + 7) // 8) if f == 1 else None
    prev = 0
    for i in range(n):
        if bits is not None and not (bits[i // 8] >> (i % 8)) & 1:
            continue
        d = r.sv()
        x = prev + d if delta else d
        x = ((x + 2 ** 63) % 2 ** 64) - 2 ** 63   # (int64 wrap, as the writer's)
        out[i] = x
        prev = x
    return out


def dbls(r, n):
    """doubles, bit-exact: a bitmap of the rows that differ from the row before, their values as float32 / float64 byte planes"""
    bits = r.raw((n + 7) // 8)
    idx = [i for i in range(n) if (bits[i // 8] >> (i % 8)) & 1]
    w = r.u8()
    if w not in (4, 8):
        raise ValueError('bad double width')
    m = len(idx)
    pl = r.raw(m * w)
    vals = []
    for i in range(m):
        b = bytes(pl[k * m + i] for k in range(w))
        vals.append(struct.unpack('<f' if w == 4 else '<d', b)[0])
    out, j, cur = [], 0, None
    for i in range(n):
        if j < m and idx[j] == i:
            cur = vals[j]
            j += 1
        out.append(cur)
    return out


def matrix(r, n):
    """rows x 360 u8: a predictor (0 none, 1 the bin to the left, 2 the row before, 3 both), then the residuals"""
    pred = r.u8()
    if pred > 3:
        raise ValueError('bad predictor')
    rows, up = [], None
    for _ in range(n):
        res = r.raw(NB)
        a = [0] * NB
        for k in range(NB):
            if pred == 1:
                p = a[k - 1] if k else 0
            elif pred == 2:
                p = up[k] if up else 0
            elif pred == 3:
                p = (a[k - 1] if k else 0) + ((up[k] - (up[k - 1] if k else 0)) if up else 0)
            else:
                p = 0
            a[k] = (res[k] + p) & 0xFF
        rows.append(bytes(a))
        up = a
    return rows


def unseal(data, tbl):
    r = Reader(data)
    if r.u8() != tbl or r.u8() != 1:
        raise ValueError('not a block of table %d / codec 1' % tbl)
    n, blen = r.uv(), r.uv()
    body = zlib.decompress(data[r.p:])
    if len(body) != blen:
        raise ValueError('block length')
    return Reader(body), n


def decode_recs(data):
    r, n = unseal(data, 2)
    t, vfo, dt, freq, ant, sid, hs = (ints(r, n, d) for d in (True, True, False, True, True, True, True))
    brg, conf, pw, lp, lat, lon, hdg, smax = (dbls(r, n) for _ in range(8))
    spec = matrix(r, n)
    return [dict(t=t[i], vfo=vfo[i], dt=dt[i], freq=freq[i], ant=ant[i], sid=sid[i], hs=hs[i], brg=brg[i], conf=conf[i], pw=pw[i],
                 lp=lp[i], lat=lat[i], lon=lon[i], hdg=hdg[i], smax=smax[i], spec=spec[i]) for i in range(n)]


def rows(db, track=None):
    strs = dict(db.execute('SELECT id, s FROM strs'))
    q = 'SELECT track, data FROM blocks WHERE tbl = 2' + (' AND track = %d' % int(track) if track is not None else '')
    out = []
    for tr, data in db.execute(q):
        for x in decode_recs(bytes(data)):
            x['track'] = tr
            x['station'] = strs.get(x['sid'], '')
            out.append(x)
    out.sort(key=lambda x: (x['t'], x['track']))
    return out


ANT = {0: 'UCA', 1: 'ULA'}


def legacy(x):
    """the legacy row's fields (the receiver's DoaRecord)"""
    compass = x['hs'] & 1
    return dict(ts=x['t'], ts_ms=x['t'] + x['dt'], vfo=x['vfo'], bearing=x['brg'], conf=x['conf'], power_db=x['pw'], lp=x['lp'],
                freq=x['freq'], antenna=ANT.get(x['ant'], 'Custom'), station=x['station'], lat=x['lat'], lon=x['lon'],
                gps_heading=0.0 if compass else x['hdg'], compass_heading=x['hdg'] if compass else 0.0,
                sensor='Compass' if compass else 'GPS', spec=x['spec'], smax=x['smax'])


def csv_line(L):
    b = int(L['bearing'] + 0.5) % 360   # (lround of a non-negative value)
    spec = ', '.join('%.2f' % (L['smax'] if u == 255 else u / 255.0 * L['smax']) for u in L['spec'])
    return ('%d, %d, %.2f, %.1f, %d, %s, 0, %s, %.6f, %.6f, %.1f, %.1f, %s, R, R, R, R, %s \n'
            % (L['ts'], b, L['conf'], L['lp'], L['freq'], L['antenna'], L['station'], L['lat'], L['lon'], L['gps_heading'],
               L['compass_heading'], L['sensor'], spec))


def main(a):
    if len(a) < 2 or a[0] not in ('info', 'csv', 'sqlite'):
        print(__doc__)
        return 2
    db = sqlite3.connect('file:%s?mode=ro' % a[1], uri=True)
    meta = dict(db.execute('SELECT key, value FROM meta'))
    if meta.get('format') != 'kraken_doa bearing archive' or meta.get('version') != '1':
        print('not a version-1 bearing archive: %r' % meta.get('format'))
        return 1
    track = int(a[3]) if len(a) > 3 else None
    if a[0] == 'info':
        print('day %s, seq %s, store %s, created %s' % (meta.get('day'), meta.get('seq'), meta.get('store'), meta.get('created')))
        for seg, k0, k1, leg, t0, t1, nr, ns, nm, raw in db.execute('SELECT seg, k0, k1, leg, t0, t1, recs, secs, mins, raw FROM segs'):
            print('  segment %d: %s, %d-%d, %d rows, %d seconds, %d minutes' % (seg, 'legacy step %d' % leg if leg else 'chunks %d-%d' % (k0, k1), t0, t1, nr, ns, nm))
        for tid, fr, n in db.execute('SELECT b.track, t.freq_hz, SUM(b.n) FROM blocks b LEFT JOIN tracks t ON t.id = b.track WHERE b.tbl = 2 GROUP BY b.track'):
            print('  track %d: %.4f MHz, %d rows' % (tid, (fr or 0) / 1e6, n))
        return 0
    rs = [legacy(x) for x in rows(db, track)]
    if a[0] == 'csv':
        with open(a[2], 'w', newline='') as f:
            for L in rs:
                f.write(csv_line(L))
    else:
        out = sqlite3.connect(a[2])
        out.executescript(
            'CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);'
            'CREATE TABLE IF NOT EXISTS entries(id INTEGER PRIMARY KEY, ts_ms INTEGER NOT NULL, decimator_id INTEGER, bearing_deg REAL,'
            ' confidence REAL, power_db REAL, freq_hz INTEGER, antenna TEXT, station_id TEXT, lat REAL, lon REAL, gps_heading REAL,'
            ' compass_heading REAL, heading_sensor TEXT, spectrum BLOB, spectrum_len INTEGER, spec_min_db REAL, spec_max_db REAL);'
            'CREATE INDEX IF NOT EXISTS idx_entries_ts ON entries(ts_ms);')
        for k, v in (('format_version', '1'), ('app', 'kraken_doa_v2'), ('created_utc', meta.get('created', ''))):
            out.execute('INSERT OR IGNORE INTO meta VALUES(?, ?)', (k, v))
        out.executemany('INSERT INTO entries(ts_ms, decimator_id, bearing_deg, confidence, power_db, freq_hz, antenna, station_id, lat, lon,'
                        ' gps_heading, compass_heading, heading_sensor, spectrum, spectrum_len, spec_min_db, spec_max_db)'
                        ' VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)',
                        [(L['ts_ms'], L['vfo'], L['bearing'], L['conf'], L['power_db'], L['freq'], L['antenna'], L['station'], L['lat'],
                          L['lon'], L['gps_heading'], L['compass_heading'], L['sensor'], L['spec'], NB, 0.0, L['smax']) for L in rs])
        out.commit()
        out.close()
    print('%d rows' % len(rs))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
