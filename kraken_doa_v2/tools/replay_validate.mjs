// node tools/replay_validate.mjs [--cpp ./rdf_cmp] [--page kraken_doa.html]   (node 18+, from kraken_doa_v2)
//
// The ⏯ log replay's worker (lrWorkerMain in kraken_doa.html), offline:
//  1. a synthetic drive around a transmitter at a KNOWN place, written as the
//     DoA logs the KrakenSDR Android app / doa_logger.cpp write - the newest
//     CSV layout (DOA_value.html lines, with and without the spaces), the
//     2021 373-field one, bearings only, and the COMPASS heading mode (the GPS
//     field garbage) - parsed and run through the heat map: the estimate must
//     land on the transmitter (this checks the conventions: spectrum index
//     counter-clockwise from the array's front, bearing clockwise from the
//     heading, the heading by mode)
//  2. damaged input is refused with a message
//  3. a 120 km drive: the heat map's window follows the vehicle by whole
//     cells (never a jump), re-anchors its frame without moving, and the
//     estimate lands on the transmitter
//  3b. the heat job's fast path (a fixed station's records: RdfSolver
//     {fast}, {partial}) vs the engine record by record - the same windows,
//     estimates and pictures to float32 rounding
//  4. --cpp: the engine port vs the C++ engine (src/rdf_engine.cpp) on the
//     records the replay made and the long drive's - every estimate, the
//     coarse window's place, the final heat map rasters, the measured
//     offset. Build it first:
//       g++ -std=c++20 -O2 -Iinclude tools/rdf_cmp.cpp src/rdf_engine.cpp -o rdf_cmp
//     Run this after changing either engine: the two must stay alike.
//  5. --cpp: the record gate's port (RdfGate) vs the C++ rdf::Gate on one
//     stream of frames and polls (a drive with stops, an intermittent
//     signal, some frames late and out of order), in each configuration -
//     distance automatic (the replay's), distance fixed, time (also across
//     the antimeridian): the same records from the same frames
//  6. --cpp: the DoA recording's gate (GateCfg::keep / {keep: true}) and its
//     row (lobe_to_row / row_q_u8 / row_q_text / row_to_lobe) - the same
//     stream with frames that have no lobe (no usable heading), stretches
//     without a position (time mode), flushes, aux values, both modes and
//     min_frames 1 / 2: the same records; and lobes -> rows -> the u8 store
//     -> the CSV's 0.01 dB text -> records: the same q / m from every form
//
// --only 1,2,3,4,5,6: these parts alone (4 = the CSV drive's records against the C++, needs 1; 5 = the
//     long drive's; 6 = the two gates' ports) - a machine with several cores runs 1,2,4 and 3 and 5 side by side
import fs from 'fs';
import os from 'os';
import path from 'path';
import {execFileSync, spawn} from 'child_process';

const arg = k => { const i = process.argv.indexOf(k); return i > 0 ? process.argv[i + 1] : null; };
const only = arg('--only'), part = n => !only || only.split(',').includes(String(n));
const page = arg('--page') || 'kraken_doa.html', cpp = arg('--cpp');
let html = fs.readFileSync(page, 'utf8');
const a = html.indexOf('  function lrWorkerMain() {'), b = html.indexOf('  // (end of lrWorkerMain)');
if (a < 0 || b < 0) { console.error('lrWorkerMain not found in ' + page); process.exit(2); }
// the worker in this scope (a vm context would be ~10x slower), its replies collected
const replies = [], self = {};
new Function('self', 'postMessage', html.slice(a, b) + '\nlrWorkerMain();')(self, m => replies.push(m));
const T = self.lrTest;
let fail = 0, n = 0;
const check = (ok, msg) => { n++; console.log(ok ? 'ok  ' : 'FAIL', msg); if (!ok) fail++; };
const load = (name, text) => { self.onmessage({data: {op: 'load', id: 1, name, buf: new TextEncoder().encode(text).buffer}}); return replies.pop(); };
const heat = msg => new Promise(res => {
  const snaps = [], ests = [], t0 = Date.now();
  const k0 = replies.length;
  self.onmessage({data: Object.assign({op: 'heat', rangeKm: 10}, msg)});
  const poll = () => {
    while (replies.length > k0) {
      const m = replies.splice(k0, 1)[0];
      if (m.op !== 'heat' || m.job !== msg.job) continue;
      snaps.push(...m.snaps); ests.push(...m.ests);
      if (m.done) return res({snaps, ests, why: m.why, recs: m.recs, ms: Date.now() - t0});
    }
    setTimeout(poll, 2);
  };
  poll();
});

// ---- 1. a synthetic drive around a transmitter at a known place
const TX = [-36.93, 174.9];
let seed = 11;
const rnd = () => { seed = (seed * 1103515245 + 12345) % 2147483648; return seed / 2147483648; };
const gauss = () => Math.sqrt(-2 * Math.log(rnd() + 1e-12)) * Math.cos(2 * Math.PI * rnd());
const pts = [];
{
  let [lat, lon] = [-36.95, 174.88], course = 60;
  for (let i = 0; i < 1200; i++) {
    if (i % 40 === 0) {
      course = (course + (rnd() < 0.5 ? -1 : 1) * (40 + 60 * rnd()) + 360) % 360;
      if (Math.hypot(lat - TX[0], lon - TX[1]) > 0.035) course = (T.rdfBrg(lat, lon, TX[0], TX[1]) + 60 * rnd() - 30 + 360) % 360;
    }
    [lat, lon] = T.rdfFromEnu(lat, lon, 13 * Math.sin(course * Math.PI / 180), 13 * Math.cos(course * Math.PI / 180));
    pts.push({t: 1729000000000 + i * 1000, lat, lon, course});
  }
}
// a MUSIC-like spectrum: 360 x 1 deg counter-clockwise from the array's front, dB above its minimum
const spectrum = peak => {
  const v = [];
  for (let i = 0; i < 360; i++) {
    const d = ((i - peak + 540) % 360) - 180, d2 = ((i - peak - 140 + 540) % 360) - 180;
    v.push(10 * Math.log10(Math.exp(-0.5 * (d / 7) ** 2) + 0.08 * Math.exp(-0.5 * (d2 / 15) ** 2) + 0.002 * rnd()));
  }
  const mn = Math.max(Math.min(...v), -100);
  return v.map(x => (Math.max(x, -100) - mn).toFixed(2));
};
const rowsFor = mode => pts.map(p => {
  const B = (T.rdfBrg(p.lat, p.lon, TX[0], TX[1]) + 2.5 * gauss() + 360) % 360;   // the measured compass bearing
  const gh = mode === 'GPS' ? p.course : 360 * rnd(), ch = mode === 'GPS' ? 360 * rnd() : p.course;   // the unused heading: garbage
  return {t: p.t, lat: p.lat.toFixed(7), lon: p.lon.toFixed(7), gh: gh.toFixed(3), ch: ch.toFixed(3), mode,
          rel: Math.round((B - p.course + 360) % 360), conf: (2 + 7 * rnd()).toFixed(2), pow: (-30 + 10 * rnd()).toFixed(1),
          spec: spectrum((p.course - B + 360) % 360)};
});
const gpsRows = rowsFor('GPS'), cmpRows = rowsFor('COMPASS');
const layouts = {
  'newest (DOA_value.html line)': rs => rs.map(r => [r.t, r.rel.toFixed(1), r.conf, r.pow, 433920000, 'UCA', 100, 'NOCALL', r.lat, r.lon, r.gh, r.ch, r.mode, 'R,R,R,R', ...r.spec].join(', ') + ', \n').join(''),
  'newest without spaces': rs => rs.map(r => [r.t, r.rel, r.conf, r.pow, 433920000, 'UCA', 100, 'NOCALL', r.lat, r.lon, r.gh, r.ch, r.mode, 'R,R,R,R', ...r.spec].join(',') + ',,, \n').join(''),
  '2021 (373 fields)': rs => rs.map(r => [r.t, r.lat, r.lon, r.gh, r.ch, r.rel, r.conf, r.pow, 400000000, 'UCA', 100, r.mode, ...r.spec].join(',') + ', \n').join(''),
  'bearings only (6 fields)': rs => rs.map(r => [r.t, r.lat, r.lon, r.gh, r.ch, r.rel].join(',') + '\r\n').join(''),
  // a spreadsheet's re-save: 13-digit timestamps as 1.72900E+12 (6 significant digits - every row at one
  // "moment", rebuilt from the track), rows padded to a common width; then the ';' + decimal-comma form
  'Excel re-save (1.729E+12 timestamps)': rs => rs.map(r => [excelTs(r.t), r.rel, r.conf, r.pow, 433920000, ' UCA', 100, ' NOCALL', r.lat, r.lon, r.gh, r.ch, ' ' + r.mode, ' R', 'R', 'R', 'R', ...r.spec].join(',') + ',,,,\r\n').join(''),
  'Excel re-save, ";" + decimal commas': rs => rs.map(r => [excelTs(r.t), r.rel, r.conf, r.pow, 433920000, ' UCA', 100, ' NOCALL', r.lat, r.lon, r.gh, r.ch, ' ' + r.mode, ' R', 'R', 'R', 'R', ...r.spec]
                                          .map(x => typeof x === 'string' && /^-?\d+\.\d+(E\+\d+)?$/.test(x) ? x.replace('.', ',') : x).join(';') + ';\r\n').join(''),
};
function excelTs(t) { const s = t.toExponential(5).toUpperCase(); return s.replace(/0+E/, 'E').replace('.E', 'E'); }
let job = 0, gpsRecs = null;
if (part(1)) for (const [lab, write] of [...Object.entries(layouts).map(([l, w]) => [l, () => w(gpsRows)]), ['COMPASS heading mode', () => layouts['newest (DOA_value.html line)'](cmpRows)]]) {
  const m = load(lab, write());
  if (m.op !== 'loaded') { check(false, `${lab}: ${m.error}`); continue; }
  const h = await heat({job: ++job, sig: 0});
  const e = h.ests[h.ests.length - 1], d = e ? T.rdfDistM(e.lat, e.lon, TX[0], TX[1]) : Infinity;
  const rt = m.info.retimed;
  check(m.info.rows === 1200 && d < 60 && !!rt === lab.startsWith('Excel'),
        `${lab}: ${m.info.rows} rows, ${h.recs} bearings in ${h.ms} ms, estimate ${d.toFixed(1)} m from the transmitter (r95 ${e ? e.r95 : '-'} m)` +
        (rt ? `; times rebuilt (${rt.how} ${rt.fixMs} ms per fix: ${(rt.durMs / 60000).toFixed(0)} min for the real 20)` : ''));
  if (lab.startsWith('newest (')) gpsRecs = T.L.solver.recs.map(r => Object.assign({}, r, {p: Float32Array.from(r.p)}));
}

// ---- 2. damaged input
if (part(2)) for (const [lab, buf] of [['empty file', new ArrayBuffer(0)], ['binary', new Uint8Array(2000).buffer], ['text, no DoA rows', new TextEncoder().encode('a,b\n1,2,3\n').buffer],
                          ['SQLite header only', new TextEncoder().encode('SQLite format 3\0' + ' '.repeat(600)).buffer]]) {
  self.onmessage({data: {op: 'load', id: 1, name: lab, buf}});
  const m = replies.pop();
  check(m.op === 'error', `${lab}: refused (${m.error || 'NOT refused'})`);
}

// ---- 3. the heat map's windows on a long drive (120 km east, the transmitter near its end): the
// coarse window follows the vehicle by whole cells - never a jump (it used to stay put until the
// vehicle was 0.7 of the range out, then jumped ~7 km) - and its frame re-anchors past 100 km
// without the window moving; the estimate still lands on the transmitter
const LTX = [-36.95, 175.95];
const longRecs = [];
{
  let [lat, lon] = [-36.96, 174.70];
  for (let i = 0; i < 3200; i++) {
    const d = T.rdfDistM(lat, lon, LTX[0], LTX[1]);
    const course = d < 3000 ? (T.rdfBrg(lat, lon, LTX[0], LTX[1]) + 90) % 360 : 92;
    [lat, lon] = T.rdfFromEnu(lat, lon, 40 * Math.sin(course * Math.PI / 180), 40 * Math.cos(course * Math.PI / 180));
    const b = (T.rdfBrg(lat, lon, LTX[0], LTX[1]) + 2.5 * gauss() + 360) % 360;
    longRecs.push({t: i * 3000, lat, lon, conf: 1, frames: 5, p: T.rdfBearingLobe(b, 3)});
  }
}
if (part(3)) {
  const S = new T.RdfSolver(10, 256), t0 = Date.now();
  let jump = 0, prev = null, frames = new Set(), reanchorJump = 0;
  for (const r of longRecs) {
    const frame0 = S.coarse && S.coarse.lat0 + ',' + S.coarse.lon0;
    S.add(r);
    const c = S.coarse.centre(), fr = S.coarse.lat0 + ',' + S.coarse.lon0;
    frames.add(fr);
    if (prev) {
      const d = T.rdfDistM(prev[0], prev[1], c[0], c[1]);
      if (frame0 && frame0 !== fr) reanchorJump = Math.max(reanchorJump, d); else jump = Math.max(jump, d);
    }
    prev = c;
  }
  const e = S.est, d = T.rdfDistM(e.lat, e.lon, LTX[0], LTX[1]), cell = S.coarse.cell;
  check(jump <= Math.SQRT2 * cell * 1.01 && frames.size >= 2 && reanchorJump <= Math.SQRT2 * cell * 1.01 && d < 100,
        `120 km drive: the coarse window moved at most ${jump.toFixed(0)} m per bearing (a cell: ${cell.toFixed(0)} m), ${frames.size - 1} new frame(s) ` +
        `on the way (the window moved ${reanchorJump.toFixed(0)} m then), estimate ${d.toFixed(0)} m from the transmitter, ${((Date.now() - t0) / longRecs.length).toFixed(1)} ms per bearing`);
}

// ---- 3b. the fast path (RdfSolver {fast}: every record from one position - a fixed station) vs the engine record
// by record: a transmitter standing 6 km out heard for 300 records (the estimate at the grid's edge along its bearing),
// then an aircraft circling 4 km out for 600 (the estimate on the station - the one place all its bearings meet; a
// fine grid there), then 60 records from a vehicle driving off (the fast path ends: the grids' L made, the records
// added one by one from there). The same windows, estimates and pictures (float32 rounding apart); {partial}: a
// record's estimate only at the edge and left partial, whole again with full()
{
  // (its own random numbers: the sections after it keep theirs)
  let sd = 7;
  const rn = () => { sd = (sd * 1103515245 + 12345) % 2147483648; return sd / 2147483648; };
  const gs = () => Math.sqrt(-2 * Math.log(rn() + 1e-12)) * Math.cos(2 * Math.PI * rn());
  const ST = [-36.90, 174.80], C0 = T.rdfFromEnu(ST[0], ST[1], 2500, 3000), TX6 = T.rdfFromEnu(ST[0], ST[1], -3000, 5200), recs = [];
  for (let i = 0; i < 960; i++) {
    let [lat, lon] = ST;
    if (i >= 900) [lat, lon] = T.rdfFromEnu(ST[0], ST[1], 25 * (i - 899), 10 * (i - 899));
    const a = i * 0.05, [tl, to] = i < 300 ? TX6 : T.rdfFromEnu(C0[0], C0[1], 4000 * Math.sin(a), 4000 * Math.cos(a));
    const b = (T.rdfBrg(lat, lon, tl, to) + 3 * gs() + 360) % 360;
    recs.push({t: i * 10000, lat, lon, conf: 1, frames: 5, p: T.rdfBearingLobe(b, 4)});
  }
  const A = new T.RdfSolver(10, 256), B = new T.RdfSolver(10, 256, {fast: true}), P = new T.RdfSolver(10, 256, {fast: true, partial: true});
  const ms = [0, 0, 0];
  let worst = 0, worstR = 0, worstM = 0, flags = 0, parts = 0, partBad = 0, conf = 0, fines = 0, ridge = 0;
  for (const r0 of recs) {
    const r = [A, B, P].map(() => Object.assign({}, r0));
    [A, B, P].forEach((S, k) => { const t0 = performance.now(); S.add(r[k]); ms[k] += performance.now() - t0; });
    const ea = A.est, eb = B.est, ep = P.est;
    if (!!ea.valid !== !!eb.valid || !!ea.edge !== !!eb.edge || !!A.fine !== !!B.fine || !!A.fine !== !!P.fine) { flags++; continue; }
    if (A.fine) fines++;
    if (ep.part) { parts++; if (!ea.edge) partBad++; }
    else if (!!ep.edge !== !!ea.edge) flags++;
    if (!ea.valid) continue;
    // (at the grid's edge: the top of a flat ridge along the bearing - float rounding picks another cell of it, as
    // C++ vs JS below)
    const d = T.rdfDistM(ea.lat, ea.lon, eb.lat, eb.lon);
    if (ea.edge || ea.mass <= 0.5) { if (d > 1) ridge++; continue; }
    conf++;
    worst = Math.max(worst, d);
    worstR = Math.max(worstR, Math.abs(ea.r95 - eb.r95) / ea.r95);
    worstM = Math.max(worstM, Math.abs(ea.mass - eb.mass));
  }
  P.full();
  const ep = P.est, ea = A.est, dp = T.rdfDistM(ea.lat, ea.lon, ep.lat, ep.lon);
  let worse = 0, cells = 0;
  for (const [ga, gb] of [[A.coarse, B.coarse], [A.fine, B.fine], [A.coarse, P.coarse], [A.fine, P.fine]]) {
    if (!ga || !gb) { worse += ga || gb ? 1 : 0; continue; }
    const x = ga.raster(12), y = gb.raster(12);
    cells += x.length;
    for (let i = 0; i < x.length; i++) if (Math.abs(x[i] - y[i]) > 1) worse++;
  }
  check(!flags && !partBad && worst < 0.01 && worstR < 1e-3 && worstM < 1e-4 && dp < 0.01 && Math.abs(ep.r95 - ea.r95) < 1e-3 * ea.r95 && !worse && conf > 100 && fines > 100 && parts > 100,
        `fast path vs the engine, a fixed station: ${recs.length} records (the last 60 driving off), confident estimates within ${worst.toFixed(4)} m (${conf}; ${ridge} at the edge elsewhere on its ridge), ` +
        `r95 within ${(worstR * 100).toFixed(4)} %, mass within ${worstM.toExponential(1)}, edge / fine-grid flags ${flags ? 'DIFFER ' + flags + ' times' : 'the same'} (${fines} with a fine grid); ` +
        `partial: ${parts} records' estimates left at the edge (${partBad} not at the edge in the engine), whole at the end within ${dp.toFixed(4)} m; ` +
        `the final pictures: ${worse} of ${cells} cells differ by more than 1; ms per record ${ms.map(x => (x / recs.length).toFixed(2)).join(' / ')} (engine / fast / partial)`);
}

// ---- 4. the port vs the C++ engine: the CSV drive's records (part 1) and the long drive's
async function cmpCpp(recs, lab) {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'rdfcmp-'));
  const buf = Buffer.alloc(4 + recs.length * (8 * 3 + 8 + 720 * 4));
  let o = buf.writeUInt32LE(recs.length, 0);
  for (const r of recs) {
    o = buf.writeDoubleLE(r.t, o); o = buf.writeDoubleLE(r.lat, o); o = buf.writeDoubleLE(r.lon, o);
    o = buf.writeFloatLE(r.conf, o); o = buf.writeInt32LE(r.frames, o);
    for (let k = 0; k < 720; k++) o = buf.writeFloatLE(r.p[k], o);
  }
  fs.writeFileSync(path.join(tmp, 'recs.bin'), buf);
  // the C++ works through them while this thread runs the JavaScript
  const child = spawn(path.resolve(cpp), [path.join(tmp, 'recs.bin'), tmp], {stdio: ['ignore', 'pipe', 'inherit']});
  let said = '';
  child.stdout.on('data', d => { said += d; });
  const ended = new Promise((res, rej) => { child.on('error', rej); child.on('close', code => code ? rej(new Error(cpp + ': exit code ' + code)) : res()); });
  ended.catch(() => {});   // (awaited below)
  // (the records as the C++ reads them: float32 lobes)
  const S = new T.RdfSolver(10, 256);
  const mine = recs.map(r => {
    S.add(Object.assign({}, r, {p: Float32Array.from(r.p)}));
    return {e: Object.assign({}, S.est), cc: S.coarse.centre(), fine: !!S.fine, cell: S.estGrid && S.estGrid.cell};
  });
  await ended;
  const off = said.trim().split(' ').map(Number);
  const est = fs.readFileSync(path.join(tmp, 'est.txt'), 'utf8').trim().split('\n').map(l => l.split(' ').map(Number));
  // (an estimate AT THE GRID'S EDGE - the transmitter outside it - is the top of a flat ridge along the
  // border: float32 vs double picks another cell of it; those are counted, the confident ones compared)
  // (a confident estimate whose top cell ties with a neighbour to float precision may sit one cell over:
  // allowed for < 1 % of them, never more than that cell)
  let worst = 0, worstR = 0, worstC = 0, flags = 0, edgeOff = 0, confN = 0, cellOff = 0, overCell = 0;
  mine.forEach(({e, cc, fine, cell}, i) => {
    const c = est[i];
    worstC = Math.max(worstC, T.rdfDistM(cc[0], cc[1], c[11], c[12]));
    if (!!e.valid !== !!c[0]) { flags++; return; }
    if (!e.valid) return;
    if (!!e.edge !== !!c[9] || fine !== !!c[10]) flags++;
    const d = T.rdfDistM(e.lat, e.lon, c[1], c[2]);
    if (e.edge || e.mass <= 0.5) { if (d > 1) edgeOff++; return; }
    confN++;
    if (d > 0.05 * cell) { cellOff++; if (d > 1.01 * Math.SQRT2 * cell) overCell++; }
    else worst = Math.max(worst, d);
    worstR = Math.max(worstR, Math.abs(e.r95 - c[4]) / c[4]);
  });
  check(cellOff <= 0.01 * confN && !overCell && worstR < 0.01 && worstC < 0.01 && !flags,
        `C++ vs JS, ${lab}: ${recs.length} records, confident estimates within ${worst.toFixed(2)} m (${cellOff} of ${confN} a cell over, a tie), r95 within ` +
        `${(worstR * 100).toFixed(3)} %, the coarse window's centre within ${worstC.toFixed(4)} m, edge / fine-grid flags ${flags ? 'DIFFER ' + flags + ' times' : 'the same'}` +
        (edgeOff ? ` (${edgeOff} estimates at the grid's edge elsewhere on its ridge)` : ''));
  for (const [g, name] of [[S.coarse, 'coarse.bin'], [S.fine, 'fine.bin']]) {
    const want = fs.readFileSync(path.join(tmp, name));
    if (!g) { check(!want.length, `${lab} ${name}: none in JS${want.length ? ' but one in C++' : ' or C++'}`); continue; }
    const got = g.raster(12);
    let worse = 0;
    for (let i = 0; i < got.length; i++) if (Math.abs(got[i] - want[i]) > 1) worse++;
    check(got.length === want.length && !worse, `${lab} ${name}: ${worse} of ${got.length} cells differ by more than 1`);
  }
  const jo = S.estGrid.offset(S.est);
  check(Math.abs(jo.off - off[0]) < 0.01 && Math.abs(jo.sd - off[1]) < 0.01, `${lab} offset JS ${jo.off.toFixed(3)} ± ${jo.sd.toFixed(3)}, C++ ${off[0].toFixed(3)} ± ${off[1].toFixed(3)}`);
  fs.rmSync(tmp, {recursive: true, force: true});
}
// ---- 5. the record gate: JS vs C++, every configuration, on one stream of frames + the sampler's polls
// (continuous: the signal never pauses, the frames in time order - the vehicle still changes speed and course)
function gateEvents(lat0 = -36.95, lon0 = 174.88, course0 = 60, continuous = false) {
  const ev = [];
  let [lat, lon] = [lat0, lon0], course = course0, t = 1729000000000, on = true, until = t + 20000;
  let v = 12;
  for (let i = 0; i < 9000; i++) {
    t += 10 * (12 + Math.floor(23 * rnd()));   // frames 3-8 / s (on 10 ms: some at a window's end exactly)
    if (t > until) {   // the signal: on 0.3-30 s, off 1-40 s; the vehicle: stops now and then
      on = continuous || !on;
      until = t + (on ? 300 + 29700 * rnd() : 1000 + 39000 * rnd());
      if (on) { v = rnd() < 0.3 ? 0 : 2 + 25 * rnd(); course = (course + 120 * rnd() - 60 + 360) % 360; }
      continue;
    }
    if (!on) {   // (the sampler polls on while the signal is off)
      if (rnd() < 0.5) ev.push({kind: 1, t: t - 1300});
      continue;
    }
    const dt = 0.3;
    [lat, lon] = T.rdfFromEnu(lat, lon, v * dt * Math.sin(course * Math.PI / 180) + 3 * gauss() * 0.3, v * dt * Math.cos(course * Math.PI / 180) + 3 * gauss() * 0.3);
    const b = (T.rdfBrg(lat, lon, TX[0], TX[1]) + 3 * gauss() + 360) % 360;
    ev.push({kind: 0, t, lat, lon, R: i > 3000 ? 300 + 4000 * rnd() : 0, conf: rnd(), p: T.rdfBearingLobe(b, 2 + 6 * rnd())});
    if (rnd() < 0.5) ev.push({kind: 1, t: t - 1300});   // (the sampler: tick - FRAME_LAG - the lateness bound)
  }
  if (continuous) return ev;
  // a quiet spell with polls only: the open window closes on time
  for (let k = 1; k <= 600; k++) ev.push({kind: 1, t: t + 100 * k - 1300});
  // some frames come late, out of order (a talker's: up to ~10 s) - the late / closed-period rules
  for (let i = ev.length - 1; i >= 0; i--) {
    if (ev[i].kind || rnd() >= 0.06) continue;
    const [e] = ev.splice(i, 1);
    ev.splice(Math.min(ev.length, i + 1 + Math.floor(60 * rnd())), 0, e);
  }
  return ev;
}
function cmpGate(ev, mode, m, s, what = '') {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'rdfgate-'));
  const nf = ev.filter(e => e.kind === 0).length;
  const buf = Buffer.alloc(4 + ev.length * 9 + nf * (8 * 3 + 4 + 720 * 4));
  let o = buf.writeUInt32LE(ev.length, 0);
  for (const e of ev) {
    o = buf.writeUInt8(e.kind, o); o = buf.writeDoubleLE(e.t, o);
    if (e.kind) continue;
    o = buf.writeDoubleLE(e.lat, o); o = buf.writeDoubleLE(e.lon, o); o = buf.writeDoubleLE(e.R, o); o = buf.writeFloatLE(e.conf, o);
    for (let k = 0; k < 720; k++) o = buf.writeFloatLE(e.p[k], o);
  }
  fs.writeFileSync(path.join(tmp, 'ev.bin'), buf);
  const cout = execFileSync(path.resolve(cpp), ['--gate', path.join(tmp, 'ev.bin'), tmp, mode, String(m), String(s)]).toString().trim().split(' ').map(Number);
  const cb = fs.readFileSync(path.join(tmp, 'gate.bin')), rl = 4 + 8 * 3 + 4 + 4 + 720 * 4, cr = [];
  for (let q = 0; q + rl <= cb.length; q += rl) {
    const p = new Float32Array(720);
    for (let k = 0; k < 720; k++) p[k] = cb.readFloatLE(q + 36 + 4 * k);
    cr.push({i: cb.readUInt32LE(q), t: cb.readDoubleLE(q + 4), lat: cb.readDoubleLE(q + 12), lon: cb.readDoubleLE(q + 20), conf: cb.readFloatLE(q + 28), frames: cb.readInt32LE(q + 32), p});
  }
  // the replay's construction (no configuration) for the automatic distance gate
  const g = mode === 'distance' && !m ? new T.RdfGate() : new T.RdfGate({mode, m, s});
  const jr = [];
  ev.forEach((e, i) => {
    const r = e.kind ? g.poll(e.t) : g.add(e.t, e.lat, e.lon, Float32Array.from(e.p), Math.fround(e.conf), e.R);
    if (r) jr.push(Object.assign({i}, r));
  });
  let bad = 0, dt = 0, dpos = 0, dp = 0;
  for (let k = 0; k < Math.max(jr.length, cr.length); k++) {
    const a = jr[k], c = cr[k];
    if (!a || !c || a.i !== c.i || a.frames !== c.frames) { bad++; continue; }
    // (time: JS keeps the window's mean time unrounded, C++ in whole ms)
    dt = Math.max(dt, Math.abs(a.t - c.t));
    dpos = Math.max(dpos, Math.abs(a.lat - c.lat), Math.abs(a.lon - c.lon));
    for (let q = 0; q < 720; q++) dp = Math.max(dp, Math.abs(a.p[q] - c.p[q]) / Math.max(c.p[q], 1e-30));
  }
  check(!bad && jr.length > 10 && dt < 1 && dpos < 1e-9 && dp < 1e-4 && g.late === cout[1] && g.far === cout[2] && (mode !== 'time' || g.late > 0),
        `record gate JS vs C++${what}, ${mode}${m ? ' ' + m + ' m' : ' automatic'}${mode === 'time' ? ', ' + s + ' s' : ''}: ${jr.length} / ${cr.length} records from ` +
        `${nf} frames, ${bad} differ in their frames or the frame that made them, times within ${dt.toFixed(3)} ms, positions within ${dpos.toExponential(1)} deg, ` +
        `lobes within ${(dp * 100).toExponential(1)} %, late ${g.late} / ${cout[1]}, beyond the distance ${g.far} / ${cout[2]}`);
  fs.rmSync(tmp, {recursive: true, force: true});
}
// the C++ recorder's gate on the events (rdf_cmp --gate2): its records, and [records, late, far, the gate without keep's
// records on the usable frames, how many of them differ from the keep gate's bearings of the map]
function runGate2(ev, mode, m, s, minFrames) {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'rdfgate2-'));
  const parts = [Buffer.alloc(4)];
  parts[0].writeUInt32LE(ev.length, 0);
  for (const e of ev) {
    const h = Buffer.alloc(9);
    h.writeUInt8(e.kind, 0); h.writeDoubleLE(e.t, 1);
    parts.push(h);
    if (e.kind) continue;
    const b = Buffer.alloc(8 * 3 + 4 + 1 + (e.p ? 720 * 4 : 0) + 24);
    let o = b.writeDoubleLE(e.lat, 0); o = b.writeDoubleLE(e.lon, o); o = b.writeDoubleLE(e.R, o); o = b.writeFloatLE(e.conf, o);
    o = b.writeUInt8(e.p ? 1 : 0, o);
    if (e.p) for (let k = 0; k < 720; k++) o = b.writeFloatLE(e.p[k], o);
    for (const x of e.aux) o = b.writeDoubleLE(x, o);
    parts.push(b);
  }
  fs.writeFileSync(path.join(tmp, 'ev.bin'), Buffer.concat(parts));
  const cout = execFileSync(path.resolve(cpp), ['--gate2', path.join(tmp, 'ev.bin'), tmp, mode, String(m), String(s), String(minFrames)]).toString().trim().split(' ').map(Number);
  const cb = fs.readFileSync(path.join(tmp, 'gate.bin')), rl = 4 + 24 + 4 + 4 + 4 + 1 + 1 + 24 + 720 * 4, cr = [];
  for (let q = 0; q + rl <= cb.length; q += rl) {
    const p = new Float32Array(720);
    for (let k = 0; k < 720; k++) p[k] = cb.readFloatLE(q + 66 + 4 * k);
    cr.push({i: cb.readUInt32LE(q), t: cb.readDoubleLE(q + 4), lat: cb.readDoubleLE(q + 12), lon: cb.readDoubleLE(q + 20), conf: cb.readFloatLE(q + 28),
             frames: cb.readInt32LE(q + 32), allFrames: cb.readInt32LE(q + 36), lobe: !!cb.readUInt8(q + 40), map: !!cb.readUInt8(q + 41),
             aux: [cb.readDoubleLE(q + 42), cb.readDoubleLE(q + 50), cb.readDoubleLE(q + 58)], p});
  }
  fs.rmSync(tmp, {recursive: true, force: true});
  return {cout, cr};
}
function cmpGate2(ev, mode, m, s, minFrames, flushes) {
  const {cout, cr} = runGate2(ev, mode, m, s, minFrames);
  const g = new T.RdfGate({mode, m, s, minFrames, keep: true, auxN: 3});
  const jr = [];
  ev.forEach((e, i) => {
    const r = e.kind === 1 ? g.poll(e.t) : e.kind === 2 ? g.flush() : g.add(e.t, e.lat, e.lon, e.p ? Float32Array.from(e.p) : null, Math.fround(e.conf), e.R, e.aux);
    if (r) jr.push(Object.assign({i}, r));
  });
  let bad = 0, dt = 0, dpos = 0, dp = 0, dx = 0, nolobe = 0, nopos = 0, maps = 0, offmap = 0;
  const same = (a, c) => (Number.isNaN(a) && Number.isNaN(c)) || Math.abs(a - c) < 1e-9;
  for (let k = 0; k < Math.max(jr.length, cr.length); k++) {
    const a = jr[k], c = cr[k];
    if (!a || !c || a.i !== c.i || a.frames !== c.frames || a.allFrames !== c.allFrames || a.lobe !== c.lobe || a.map !== c.map) { bad++; continue; }
    if (!c.lobe) nolobe++;
    if (c.map) maps++;
    else if (c.lobe) offmap++;
    if (Number.isNaN(c.lat)) nopos++;
    dt = Math.max(dt, Math.abs(a.t - c.t));
    if (!same(a.lat, c.lat) || !same(a.lon, c.lon)) dpos = Infinity;
    else if (!Number.isNaN(c.lat)) dpos = Math.max(dpos, Math.abs(a.lat - c.lat), Math.abs(a.lon - c.lon));
    for (let q = 0; q < 3; q++) dx = Math.max(dx, Math.abs(a.aux[q] - c.aux[q]) / Math.max(1, Math.abs(c.aux[q])));
    for (let q = 0; q < 720; q++) dp = Math.max(dp, Math.abs(a.p[q] - c.p[q]) / Math.max(c.p[q], 1e-30));
  }
  check(!bad && jr.length > 10 && dt < 1 && dpos < 1e-9 && dp < 1e-4 && dx < 1e-12 && nolobe > 0 && maps > 0 && offmap > 0 && (mode !== 'time' || nopos > 0) &&
        g.late === cout[1] && g.far === cout[2],
        `recorder's gate JS vs C++, ${mode}${m ? ' ' + m + ' m' : ' automatic'}${mode === 'time' ? ', ' + s + ' s' : ''}, min ${minFrames}: ${jr.length} / ${cr.length} records ` +
        `(${maps} bearings of the map, ${offmap} with a lobe off the map, ${nolobe} without a lobe, ${nopos} without a position, ${flushes} flushes), ${bad} differ, times within ${dt.toFixed(3)} ms, positions within ` +
        `${dpos.toExponential(1)} deg, aux within ${dx.toExponential(1)}, lobes within ${(dp * 100).toExponential(1)} %, late ${g.late} / ${cout[1]}`);
}
// G1-G3 (the coordinator's review of A5): a continuous signal - the recorder's gate's bearings of the map are
// EXACTLY the records of the gate without keep fed with the usable frames only (count, the frame that made each,
// time, position, conf, frames, lobe: ===); the frames without a lobe (stops, long turns) give rows off the map
function gateIdentity(mode, m, s, minFrames) {
  const ev = gateEvents(-36.95, 174.88, 60, true).map(e => Object.assign({}, e));
  let drop = 0;
  for (let i = 0; i < ev.length; i++) {
    const e = ev[i];
    if (e.kind) continue;
    if (rnd() < 0.3 || i % 1400 >= 1100) e.p = null;
    // a short GPS dropout (~3-8 s; the sampler's frames then: no usable heading, no position) inside stretches
    if (i % 700 >= 430 && i % 700 < 455) { e.p = null; e.lat = e.lon = NaN; drop++; }
    e.aux = [rnd(), rnd(), rnd()];
  }
  const old = new T.RdfGate({mode, m, s, minFrames}), g = new T.RdfGate({mode, m, s, minFrames, keep: true, auxN: 3});
  const ro = [], rk = [];
  let off = 0, offLobe = 0, polls = 0;
  ev.forEach(e => {
    if (e.kind) {
      polls++;
      const a = old.poll(e.t), b = g.poll(e.t);
      if (a) ro.push(a);
      if (b) rk.push(b);
      return;
    }
    if (e.p) { const a = old.add(e.t, e.lat, e.lon, e.p, e.conf, e.R); if (a) ro.push(a); }
    const b = g.add(e.t, e.lat, e.lon, e.p, e.conf, e.R, e.aux);
    if (b) rk.push(b);
  });
  const mp = rk.filter(r => r.map);
  for (const r of rk) if (!r.map) { off++; if (r.lobe) offLobe++; }
  let bad = 0;
  for (let k = 0; k < Math.max(ro.length, mp.length); k++) {
    const a = ro[k], b = mp[k];
    if (!a || !b || a.t !== b.t || a.lat !== b.lat || a.lon !== b.lon || a.conf !== b.conf || a.frames !== b.frames || a.p.some((x, q) => x !== b.p[q])) bad++;
  }
  // the C++ gate on the same events: its bearings of the map against its gate without keep, bit for bit
  const {cout} = runGate2(ev, mode, m, s, minFrames);
  // (time mode, min 1: no lobe window ends short of its frames - only a flush, none here, puts one with a lobe off the map)
  check(!bad && ro.length > 20 && off > 0 && (offLobe > 0 || mode === 'time' && minFrames < 2) && drop > 0 && cout[3] > 20 && cout[4] === 0,
        `continuous signal, ${mode}${m ? ' ' + m + ' m' : ' automatic'}${mode === 'time' ? ', ' + s + ' s' : ''}, min ${minFrames}: the recorder's gate's ` +
        `bearings of the map === the gate on the usable frames: JS ${mp.length} / ${ro.length} records, ${bad} differ; C++ ${cout[3]} records, ${cout[4]} differ; ` +
        `${off} rows off the map (${offLobe} of them with a lobe: a stop / a long turn ended them), ${polls} polls, ${drop} frames of GPS dropouts (no lobe, no position)`);
}
// the row: lobes (records of the recorder's gate) at 0.1-deg headings -> C++ and JS lobe_to_row, the store's u8, q / m,
// the CSV's text (u / 255 * smax at 0.01 dB) read back -> the same q / m; the lobe rebuilt alike
function cmpRowForm(ev) {
  const lobes = ev.filter(e => e.kind === 0 && e.p).slice(0, 4000).filter((e, i) => i % 20 === 0).map(e => e.p);
  // + a sharp lobe and a nearly flat one
  lobes.push(T.rdfBearingLobe(123.4, 0.3), Float32Array.from({length: 720}, (x, k) => 1 + 0.01 * Math.cos(k * Math.PI / 360)));
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'rdfrow-')), hs = lobes.map(() => T.rdfRowRound(360 * rnd(), 10));
  const b = Buffer.alloc(lobes.length * (8 + 720 * 4));
  let o = 0;
  lobes.forEach((p, i) => { o = b.writeDoubleLE(hs[i], o); for (let k = 0; k < 720; k++) o = b.writeFloatLE(p[k], o); });
  fs.writeFileSync(path.join(tmp, 'in.bin'), b);
  execFileSync(path.resolve(cpp), ['--row', path.join(tmp, 'in.bin'), path.join(tmp, 'out.bin')]);
  const c = fs.readFileSync(path.join(tmp, 'out.bin')), rl = 360 * 8 + 360 + 8 + 4 + 360 * 4 + 720 * 4;
  let dspec = 0, ubad = 0, mbad = 0, qbad = 0, tbad = 0, dl = 0, smaxOff = 0;
  lobes.forEach((p, i) => {
    const q0 = i * rl, js = T.rdfLobeToRow(p, hs[i]);
    for (let d = 0; d < 360; d++) dspec = Math.max(dspec, Math.abs(js[d] - c.readDoubleLE(q0 + 8 * d)));
    const u = c.subarray(q0 + 2880, q0 + 3240), smax = c.readDoubleLE(q0 + 3240), m = c.readInt32LE(q0 + 3248);
    if (Math.abs(smax * 100 - Math.round(smax * 100)) > 1e-9) smaxOff++;
    let jmax = 0;
    for (let d = 0; d < 360; d++) jmax = Math.max(jmax, js[d]);
    for (let d = 0; d < 360; d++) if (Math.max(0, Math.min(255, Math.round(js[d] / jmax * 255))) !== u[d]) ubad++;
    const A = T.rdfRowQU8(u, smax);
    if (A.m !== m) mbad++;
    for (let d = 0; d < 360; d++) if (A.q[d] !== c.readInt32LE(q0 + 3252 + 4 * d)) qbad++;
    // the CSV: the store's row printed (doa_logger.cpp: u / 255 * smax, the top value smax, 2 dp)
    const txt = Array.from(u, x => Number((x === 255 ? smax : x / 255 * smax).toFixed(2)));
    const B = T.rdfRowQText(txt);
    if (B.m !== A.m) tbad++;
    for (let d = 0; d < 360; d++) if (B.q[d] !== A.q[d]) tbad++;
    const jl = T.rdfRowToLobe(A.q, A.m, hs[i]);
    for (let k = 0; k < 720; k++) { const cv = c.readFloatLE(q0 + 4692 + 4 * k); dl = Math.max(dl, Math.abs(jl[k] - cv) / Math.max(cv, 1e-30)); }
  });
  check(dspec < 1e-9 && !ubad && !mbad && !qbad && !tbad && !smaxOff && dl < 1e-6,
        `the row, C++ vs JS, ${lobes.length} lobes at 0.1-deg headings: spectra within ${dspec.toExponential(1)} dB, u8 ${ubad} differ, smax not on 0.01 dB ${smaxOff}, ` +
        `m ${mbad} / q ${qbad} differ, the CSV text's q / m ${tbad} differ from the store's, rebuilt lobes within ${(dl * 100).toExponential(1)} %`);
  fs.rmSync(tmp, {recursive: true, force: true});
}
function gates() {
  const ev = gateEvents();
  cmpGate(ev, 'distance', 0, 10);
  cmpGate(ev, 'distance', 40, 10);
  cmpGate(ev, 'time', 0, 7);
  cmpGate(ev, 'time', 25, 30);
  cmpGate(gateEvents(-17.0, 179.9995, 90), 'time', 1000, 7, ' across the antimeridian');
  // 6. the recorder's gate and its rows
  const ev2 = gateEvents().map(e => Object.assign({}, e));
  let flushes = 0;
  for (let i = 0; i < ev2.length; i++) {
    const e = ev2[i];
    if (e.kind) continue;
    if (rnd() < 0.3 || i % 1400 >= 1100) e.p = null;           // no usable heading (now and then; stretches of ~60 s: a stop, a long turn)
    if (i % 700 >= 430 && i % 700 < 455) { e.p = null; e.lat = e.lon = NaN; }   // a short GPS dropout: no lobe, no position
    e.aux = [rnd() * 40, -100 * rnd(), Math.floor(1000 * rnd())];
    if (rnd() < 0.004) { ev2.splice(i + 1, 0, {kind: 2, t: e.t}); flushes++; }   // a Reset / a station change
  }
  // a stretch without a position (time mode: no fix)
  const ev2t = ev2.map((e, i) => e.kind === 0 && i % 1000 < 150 ? Object.assign({}, e, {lat: NaN, lon: NaN}) : e);
  cmpGate2(ev2, 'distance', 0, 1, 2, flushes);
  cmpGate2(ev2, 'distance', 100, 1, 2, flushes);
  cmpGate2(ev2t, 'time', 0, 1, 2, flushes);
  cmpGate2(ev2t, 'time', 25, 0.3, 1, flushes);
  gateIdentity('distance', 0, 1, 2);
  gateIdentity('distance', 100, 1, 2);
  gateIdentity('time', 0, 1, 2);
  gateIdentity('time', 25, 0.3, 1);
  cmpRowForm(ev2);
}
if (cpp) {
  if (gpsRecs && part(4)) await cmpCpp(gpsRecs, 'CSV drive');
  if (part(5)) await cmpCpp(longRecs, '120 km drive');
  if (part(6)) gates();
} else console.log('(the C++ comparison: build tools/rdf_cmp.cpp and pass --cpp ./rdf_cmp)');
console.log(fail ? `${fail} of ${n} FAILED` : `all ${n} passed`);
process.exit(fail ? 1 : 0);
