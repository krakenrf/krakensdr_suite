#!/usr/bin/env python3
"""Read a DoA recording archive (bearing_archive/<day>.bha) without kraken_doa.

kraken_doa moves the oldest part of its DoA recording (bearing_history.sqlite)
into these files when the store reaches its size limit (docs/dev/bearing-history.md,
"Archive format"). An archive is an SQLite file of zlib-deflated blocks; this
tool needs only the Python standard library (sqlite3, zlib).

  bh_archive.py info <file.bha>                     what it holds (days, tracks, rows)
  bh_archive.py csv <file.bha> <out.csv> [track]    the DoA rows as the legacy CSV (DOA_value.html lines)
  bh_archive.py sqlite <file.bha> <out.sqlite> [track]   ... as the legacy SQLite log (entries + meta)

  A day is often several files (a file stops taking rows at 4 % of the archive limit:
  <day>.bha, <day>_2.bha, ...). Read them together - the rows once, in recording order:
  bh_archive.py info|csv|sqlite -o <out> [--track N] [--day YYYY-MM-DD] [--of STORE] <file.bha|folder> ...
                                                    every file given and every *.bha of a folder given;
                                                    --day: only that day's files, --of: only that store's
                                                    (the list's "store"); files of two stores are never
                                                    mixed (it stops and names them: give --of)
  options: --store <bearing_history.sqlite>         leave out the segments that store still holds
                                                    (a rotation that was cut off between the archive's
                                                    write and the store's delete: the receiver removes
                                                    them at its next start) - in that store's files only

IDs in the history (2026-12-05): a file can also hold the IDs' pieces (table idblk:
per track and minute every ID's bearing per second - bearing-history.md "IDs in the
history"); info lists them per track (pieces, the minutes they span). No legacy format
either: csv / sqlite don't write them.

The legacy formats are the KrakenSDR Android app's and the receiver's own DoA
log files: the page's replay (File mode) opens them. Every field is the
archive's; the CSV's spectrum values are the receiver's export's (u / 255 x
max) - a value can differ from the receiver's own CSV in the last printed
digit where the receiver's floating point rounds differently. The per-second
history and the per-minute histograms (tables 1 and 3) are not written: they
have no legacy format.

It streams: the blocks are read one at a time and merged in time order (one
block per track open at most), so a full-size file (256 MB) needs tens of MB of
memory, not the file's rows.
"""
import heapq
import itertools
import operator
import os
import sqlite3
import struct
import sys
import zlib

NB = 360
NONE = -(2 ** 31)
ROWS_MAX = 8192           # a block holds at most this many rows (the receiver's reader refuses more)
_AND = (255).__and__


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
    if f not in (0, 1):
        raise ValueError('bad column')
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
    inter = bytearray(m * w)
    for k in range(w):                      # byte planes -> values (slices: no per-byte Python)
        inter[k::w] = pl[k * m:(k + 1) * m]
    vals = struct.unpack('<%d%s' % (m, 'f' if w == 4 else 'd'), bytes(inter))
    out, j, cur = [], 0, None
    for i in range(n):
        if j < m and idx[j] == i:
            cur = vals[j]
            j += 1
        out.append(cur)
    return out


def matrix(r, n):
    """rows x 360 u8: a predictor (0 none, 1 the bin to the left, 2 the row before, 3 both), then the residuals.
    The predictors undone with running sums (the C-level accumulate / map): sub = a prefix sum, up = + the row
    before, sub-up = a prefix sum + the row before (the row before's differences telescope)"""
    pred = r.u8()
    if pred > 3:
        raise ValueError('bad predictor')
    rows, up = [], None
    for _ in range(n):
        res = r.raw(NB)
        if pred == 0 or (pred == 2 and up is None):
            a = bytes(res)
        elif pred == 1 or (pred == 3 and up is None):
            a = bytes(map(_AND, itertools.accumulate(res)))
        elif pred == 2:
            a = bytes(map(_AND, map(operator.add, res, up)))
        else:
            a = bytes(map(_AND, map(operator.add, itertools.accumulate(res), up)))
        rows.append(a)
        up = a
    return rows


def unseal(data, tbl):
    r = Reader(data)
    if r.u8() != tbl or r.u8() != 1:
        raise ValueError('not a block of table %d / codec 1' % tbl)
    n, blen = r.uv(), r.uv()
    if n > ROWS_MAX or blen > n * 2000 + 64:   # (checked before anything is inflated)
        raise ValueError('block sizes out of range')
    d = zlib.decompressobj()
    body = d.decompress(data[r.p:], blen + 1)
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


def rows(db, track=None, held=None):
    """the DoA rows in (t, track) order, streamed: blocks in order of their first row, merged (heapq); a block is
    decoded when the merge reaches its first row. held: (k_done, leg_step) - segments past them are left out"""
    strs = dict(db.execute('SELECT id, s FROM strs'))
    segs = {seg: (k1, leg) for seg, k1, leg in db.execute('SELECT seg, k1, leg FROM segs')}
    q = 'SELECT id, seg, track, t0 FROM blocks WHERE tbl = 2' + (' AND track = %d' % int(track) if track is not None else '') + ' ORDER BY t0, track, id'
    blocks = []
    for bid, seg, tr, t0 in db.execute(q):
        if held is not None:
            k1, leg = segs.get(seg, (0, 0))
            if (leg > 0 and leg > held[1]) or (leg == 0 and k1 > held[0]):
                continue
        blocks.append((t0, tr, bid))
    heap, nb, serial = [], 0, itertools.count()

    def push(it, tr):
        x = next(it, None)
        if x is not None:
            heapq.heappush(heap, (x['t'], tr, next(serial), x, it))
    while heap or nb < len(blocks):
        while nb < len(blocks) and (not heap or blocks[nb][0] <= heap[0][0]):
            t0, tr, bid = blocks[nb]
            nb += 1
            data = db.execute('SELECT data FROM blocks WHERE id = ?', (bid,)).fetchone()[0]
            push(iter(decode_recs(bytes(data))), tr)
        if not heap:
            continue
        _, tr, _, x, it = heapq.heappop(heap)
        x['track'] = tr
        x['station'] = strs.get(x['sid'], '')
        yield x
        push(it, tr)


ANT = {0: 'UCA', 1: 'ULA'}


# hs: bit 0 compass; a DATA POINT of the recording (bit 1, the receiver's
# bearing_history.hpp PT_*): bit 2 a bearing of the map (the heat map took
# it), bits 3-5 the heading's source (1 GPS course, 2 compass, 3 static,
# 4 typed), bit 6 made by time (else by distance), bits 8-17 the frames in
# its lobe (> 0: the spectrum is that lobe at its heading), bits 18-27 all
# its frames (both capped at 1023)
KIND = {0: 'none', 1: 'gps', 2: 'compass', 3: 'static', 4: 'typed'}


def point(hs):
    """a data point's facts from its hs (None: a frame's row, an older recording)"""
    if not hs & 2:
        return None
    return dict(map=bool(hs & 4), kind=KIND.get((hs >> 3) & 7, str((hs >> 3) & 7)), mode='time' if hs & 64 else 'distance',
                frames=(hs >> 8) & 1023, all_frames=(hs >> 18) & 1023)


def legacy(x):
    """the legacy row's fields (the receiver's DoaRecord; row_flags: a data point's hs, else 0)"""
    compass = x['hs'] & 1
    return dict(ts=x['t'], ts_ms=x['t'] + x['dt'], vfo=x['vfo'], bearing=x['brg'], conf=x['conf'], power_db=x['pw'], lp=x['lp'],
                freq=x['freq'], antenna=ANT.get(x['ant'], 'Custom'), station=x['station'], lat=x['lat'], lon=x['lon'],
                gps_heading=0.0 if compass else x['hdg'], compass_heading=x['hdg'] if compass else 0.0,
                sensor='Compass' if compass else 'GPS', spec=x['spec'], smax=x['smax'], row_flags=x['hs'] if x['hs'] & 2 else 0)


def csv_line(L):
    b = int(L['bearing'] + 0.5) % 360   # (lround of a non-negative value)
    sm = L['smax']
    spec = ', '.join('%.2f' % (sm if u == 255 else u / 255.0 * sm) for u in L['spec'])
    f14 = 'P%d' % L['row_flags'] if L['row_flags'] else 'R'   # (a data point: P<flags>, as the receiver's export)
    return ('%d, %d, %.2f, %.1f, %d, %s, 0, %s, %.6f, %.6f, %.1f, %.1f, %s, %s, R, R, R, %s \n'
            % (L['ts'], b, L['conf'], L['lp'], L['freq'], L['antenna'], L['station'], L['lat'], L['lon'], L['gps_heading'],
               L['compass_heading'], L['sensor'], f14, spec))


def opt(a, name, has_value=True):
    """remove --name [value] from a; its value (True for a flag) or None"""
    if name not in a:
        return None
    i = a.index(name)
    if not has_value:
        del a[i]
        return True
    if i + 1 >= len(a):
        raise SystemExit('%s needs a value' % name)
    v = a[i + 1]
    del a[i:i + 2]
    return v


def open_archive(path):
    db = sqlite3.connect('file:%s?mode=ro' % path, uri=True)
    meta = dict(db.execute('SELECT key, value FROM meta'))
    if meta.get('format') != 'kraken_doa bearing archive' or meta.get('version') != '1':
        db.close()
        return None, meta
    return db, meta


def select(inputs, day, store):
    """the archives given (files, folders' *.bha), of that day / store, in recording order (seq); [(path, db, meta)]"""
    paths = []
    for x in inputs:
        if os.path.isdir(x):
            paths += sorted(os.path.join(x, f) for f in os.listdir(x) if f.endswith('.bha'))
        else:
            paths.append(x)
    out = []
    for p in paths:
        db, meta = open_archive(p)
        if db is None:
            raise SystemExit('not a version-1 bearing archive: %s (%r)' % (p, meta.get('format')))
        if (day and meta.get('day') != day) or (store and meta.get('store') != store):
            db.close()
            continue
        out.append((p, db, meta))
    stores = sorted({m.get('store', '') for _, _, m in out})
    if len(stores) > 1:
        raise SystemExit('files of %d stores (%s): give --of <store> - a day of one store at a time' % (len(stores), ', '.join(stores)))
    if not out:
        raise SystemExit('no archive matches')
    out.sort(key=lambda x: int(x[2].get('seq', 0)))
    return out


def id_info(db, indent):
    """the IDs' pieces of a file per track (pieces, points, minutes): lines"""
    if not db.execute("SELECT name FROM sqlite_master WHERE name = 'idblk'").fetchone():
        return []
    out = []
    for tr, fr, nb, npc, t0, t1 in db.execute('SELECT b.track, t.freq_hz, COUNT(*), SUM(b.n), MIN(b.t0), MAX(b.t1) FROM idblk b JOIN segs s ON s.seg = b.seg'
                                              ' LEFT JOIN tracks t ON t.id = b.track GROUP BY b.track'):
        out.append('%strack %d: %.4f MHz, IDs: %d pieces (minutes %d-%d) in %d blocks' % (indent, tr, (fr or 0) / 1e6, npc, t0, t1, nb))
    return out


def all_rows(files, track, held, held_store):
    """the rows of several files of one store merged in (t, track) order - each row once (a segment is in one file)"""
    its = [rows(db, track, held if held is not None and meta.get('store') == held_store else None) for _, db, meta in files]
    return heapq.merge(*its, key=lambda x: (x['t'], x['track']))


def main(a):
    a = list(a)
    held, held_store = None, None
    if '--store' in a:
        i = a.index('--store')
        st = sqlite3.connect('file:%s?mode=ro' % a[i + 1], uri=True)
        m = dict(st.execute("SELECT key, value FROM meta WHERE key IN ('k_done', 'leg_step', 'store')"))
        held = (int(m.get('k_done', 0)), int(m.get('leg_step', 0)))
        held_store = m.get('store')
        st.close()
        a = a[:i] + a[i + 2:]
    if len(a) < 2 or a[0] not in ('info', 'csv', 'sqlite'):
        print(__doc__)
        return 2
    out_path = opt(a, '-o')
    if out_path is not None or a[0] == 'info' and (len(a) > 2 or os.path.isdir(a[1]) or '--day' in a or '--of' in a):
        # several files / a folder / a day
        tr = opt(a, '--track')
        track = int(tr) if tr is not None else None
        day, store = opt(a, '--day'), opt(a, '--of')
        files = select(a[1:], day, store)
        if a[0] == 'info':
            tot = 0
            for p, db, meta in files:
                n = db.execute('SELECT COALESCE(SUM(n), 0) FROM blocks WHERE tbl = 2').fetchone()[0]
                tot += n
                print('%s: day %s, seq %s, store %s, %d rows' % (os.path.basename(p), meta.get('day'), meta.get('seq'), meta.get('store'), n))
                for line in id_info(db, '  '):
                    print(line)
            print('%d file(s), %d rows' % (len(files), tot))
            return 0
        if out_path is None:
            raise SystemExit('-o <out> needed')
        return write(a[0], out_path, all_rows(files, track, held, held_store), files[0][2])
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
        for line in id_info(db, '  '):
            print(line)
        return 0
    return write(a[0], a[2], rows(db, track, held if held is not None and meta.get('store') == held_store else None), meta)


def write(kind, path, it, meta):
    n = 0
    if kind == 'csv':
        with open(path, 'w', newline='') as f:
            for x in it:
                f.write(csv_line(legacy(x)))
                n += 1
    else:
        out = sqlite3.connect(path)
        out.executescript(
            'CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);'
            'CREATE TABLE IF NOT EXISTS entries(id INTEGER PRIMARY KEY, ts_ms INTEGER NOT NULL, decimator_id INTEGER, bearing_deg REAL,'
            ' confidence REAL, power_db REAL, freq_hz INTEGER, antenna TEXT, station_id TEXT, lat REAL, lon REAL, gps_heading REAL,'
            ' compass_heading REAL, heading_sensor TEXT, spectrum BLOB, spectrum_len INTEGER, spec_min_db REAL, spec_max_db REAL,'
            ' row_flags INTEGER);'
            'CREATE INDEX IF NOT EXISTS idx_entries_ts ON entries(ts_ms);')
        for k, v in (('format_version', '1'), ('app', 'kraken_doa_v2'), ('created_utc', meta.get('created', ''))):
            out.execute('INSERT OR IGNORE INTO meta VALUES(?, ?)', (k, v))
        ins = ('INSERT INTO entries(ts_ms, decimator_id, bearing_deg, confidence, power_db, freq_hz, antenna, station_id, lat, lon,'
               ' gps_heading, compass_heading, heading_sensor, spectrum, spectrum_len, spec_min_db, spec_max_db, row_flags)'
               ' VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)')
        batch = []
        for x in it:
            L = legacy(x)
            batch.append((L['ts_ms'], L['vfo'], L['bearing'], L['conf'], L['power_db'], L['freq'], L['antenna'], L['station'], L['lat'],
                          L['lon'], L['gps_heading'], L['compass_heading'], L['sensor'], L['spec'], NB, 0.0, L['smax'],
                          L['row_flags'] or None))
            if len(batch) >= 5000:
                out.executemany(ins, batch)
                n += len(batch)
                batch = []
        out.executemany(ins, batch)
        n += len(batch)
        out.commit()
        out.close()
    print('%d rows' % n)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
