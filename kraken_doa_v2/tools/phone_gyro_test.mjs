// A vehicle's heading from a phone's gyroscope and the GPS course (kraken_doa.html, class PhGyro;
// docs/dev/nav-phone-position.md "The gyroscope"), on simulated drives - no real phone's sensors:
//
//   node tools/phone_gyro_test.mjs [drives]
//
// The device is mounted at a random angle in a vehicle that pitches and rolls; its events carry the
// W3C angles, rounded to 0.1 deg, with drift, a scale error and noise; the GPS course comes once a
// second, 0.3 s late, lagging the vehicle by 0.7 s, with noise.
import fs from 'fs';
import path from 'path';
import {fileURLToPath} from 'url';

const H = fs.readFileSync(path.join(path.dirname(fileURLToPath(import.meta.url)), '..', 'kraken_doa.html'), 'utf8').replace(/\r/g, '');
const src = H.slice(H.indexOf('  class PhGyro {'), H.indexOf('  // PHONE GYRO END'));
const PhGyro = new Function(src + '\nreturn PhGyro;')();
let fails = 0;
const check = (c, what) => { console.log((c ? 'PASS ' : 'FAIL ') + what); if (!c) fails++; };
const D = Math.PI / 180, wrap = d => ((d % 360) + 540) % 360 - 180;
function rng(seed) { let s = seed >>> 0; return () => { s = (s + 0x6D2B79F5) >>> 0; let t = s; t = Math.imul(t ^ (t >>> 15), t | 1); t ^= t + Math.imul(t ^ (t >>> 7), t | 61); return ((t ^ (t >>> 14)) >>> 0) / 4294967296; }; }
const mul = (a, b) => a.map(r => [0, 1, 2].map(j => r[0] * b[0][j] + r[1] * b[1][j] + r[2] * b[2][j]));
const Rx = a => [[1, 0, 0], [0, Math.cos(a), -Math.sin(a)], [0, Math.sin(a), Math.cos(a)]];
const Ry = a => [[Math.cos(a), 0, Math.sin(a)], [0, 1, 0], [-Math.sin(a), 0, Math.cos(a)]];
const Rz = a => [[Math.cos(a), -Math.sin(a), 0], [Math.sin(a), Math.cos(a), 0], [0, 0, 1]];
function angles(R) {   // Rz(alpha) Rx(beta) Ry(gamma), in the ranges a browser gives, rounded as it does
  let b = Math.asin(Math.max(-1, Math.min(1, R[2][1]))) / D, a = Math.atan2(-R[0][1], R[1][1]) / D, g = Math.atan2(-R[2][0], R[2][2]) / D;
  if (Math.abs(g) > 90) { g -= 180 * Math.sign(g); b = 180 * (b < 0 ? -1 : 1) - b; a += 180; }
  const r = v => Math.round(v * 10) / 10;
  return [r(((a % 360) + 360) % 360), r(b), r(g)];
}

// plan: [[seconds, speed m/s, turn rate deg/s (clockwise)], ...]; speed < 0: reversing
// mountAt: [[from s, yaw, pitch, roll of the device in the vehicle], ...]
function drive(plan, {seed = 1, drift = 0.02, scale = 1.01, mountAt = null, wobble = 1, noise = 1} = {}) {
  const R = rng(seed), gauss = () => Math.sqrt(-2 * Math.log(1 - R())) * Math.cos(2 * Math.PI * R());
  mountAt = mountAt || [[0, 360 * R(), -20 + 110 * R(), -90 + 180 * R()]];
  const G = new PhGyro(), out = [], dt = 1 / 50;
  let hd = 360 * R(), v = 0, lag = hd, t = 0, gps = null, sent = [], turnedAll = 0;
  const T0 = 1.8e12;
  for (const [sec, vv, w] of plan) {
    for (let k = 0; k < Math.round(sec / dt); k++, t += dt) {
      v += Math.max(-3 * dt, Math.min(3 * dt, vv - v));
      const moving = Math.abs(v) > 0.5, rate = moving ? w : 0;
      hd += rate * dt;
      turnedAll += rate * dt;
      lag += wrap(hd - lag) * dt / 0.7;
      const pitch = moving ? wobble * (3 * Math.sin(t / 17) + 0.8 * Math.sin(t * 5)) : 0, roll = moving ? wobble * (0.15 * rate + 0.8 * Math.sin(t * 7)) : 0;
      let m = mountAt[0];
      for (const x of mountAt) if (t >= x[0]) m = x;
      const yaw = hd + (scale - 1) * turnedAll + drift * t + 0.05 * gauss();
      const A = mul(mul(mul(Rz(-yaw * D), Rx(pitch * D)), Ry(roll * D)), mul(mul(Rz(m[1] * D), Rx(m[2] * D)), Ry(m[3] * D)));
      const now = Math.round(T0 + t * 1000);
      G.orient(...angles(A), now);
      if (Math.floor(t) !== Math.floor(t - dt)) {
        const s = Math.abs(v), c = s < 0.5 ? null : ((lag + (v < 0 ? 180 : 0) + noise * (0.7 + 4 / s) * gauss()) % 360 + 360) % 360;
        sent.push({at: now + 300, t: now, c, s: Math.max(0, s + 0.05 * gauss())});
      }
      while (sent.length && sent[0].at <= now) { const f = sent.shift(); G.fix(f.c, f.s, f.t, now); if (f.c !== null && f.s >= 2) gps = f.c; }
      const h = G.heading();
      out.push({t, v, rate, err: h === null ? null : wrap(h - hd), gps: gps === null ? null : wrap(gps - hd)});
    }
  }
  return out;
}
const abs = a => a.map(Math.abs).sort((x, y) => x - y), pct = (a, p) => a[Math.min(a.length - 1, Math.floor(p * a.length))];
const known = (o, a, b) => o.filter(x => x.t >= a && x.t < b && x.err !== null).map(x => x.err);
const part = (o, a, b) => { const n = o.filter(x => x.t >= a && x.t < b).length; return known(o, a, b).length / n; };
const show = x => x === undefined ? '-' : x.toFixed(1);

{
  const N = +process.argv[2] || 40, E = [], ET = [], GT = [], learned = [], M = [];
  let some = 0, all = 0;
  for (let s = 1; s <= N; s++) {
    const R = rng(1000 + s), plan = [[5, 0, 0]];
    for (let i = 0; i < 25; i++) {
      const v = 7 + 18 * R(), k = R(), side = R() < 0.5 ? -1 : 1;
      plan.push([8 + 25 * R(), v, 0]);
      if (k < 0.45) plan.push([4 + 3 * R(), 5 + 3 * R(), side * 18]);                 // a corner
      else if (k < 0.65) plan.push([20, v, side * 2]);                                // a long bend
      else if (k < 0.8) for (let j = 0; j < 6; j++) plan.push([4, 14, side * (j % 2 ? -12 : 12)]);   // a winding road
      else plan.push([10 + 50 * R(), 0, 0]);                                          // the lights
    }
    const o = drive(plan, {seed: s, drift: 0.06 * (R() - 0.5), scale: 1 + 0.03 * (R() - 0.5)});
    const first = o.find(x => x.err !== null);
    learned.push(first ? first.t : 1e9);
    M.push(Math.max(...known(o, 0, 1e9).map(Math.abs)));
    const after = o.filter(x => first && x.t >= first.t);
    all += after.length;
    some += after.filter(x => x.err !== null).length;
    for (const x of after) if (x.err !== null) { E.push(x.err); if (Math.abs(x.rate) > 8 && x.gps !== null) { ET.push(x.err); GT.push(x.gps); } }
  }
  const e = abs(E), et = abs(ET), gt = abs(GT);
  console.log(`  ${N} drives: error median ${show(pct(e, 0.5))}, 95 % ${show(pct(e, 0.95))}, worst ${show(e[e.length - 1])} deg; in turns 95 % ${show(pct(et, 0.95))} (the GPS course ${show(pct(gt, 0.95))}); ` +
              `known ${(100 * some / all).toFixed(1)} % of the time after ${show(pct(abs(learned), 0.5))} s (worst ${show(Math.max(...learned))})`);
  check(pct(e, 0.95) < 4 && e[e.length - 1] < 10, 'any mount, corners, bends, winding roads, lights: within 4 deg 95 % of the time, never 10 off');
  check(pct(et, 0.95) < 5 && pct(gt, 0.95) > 3 * pct(et, 0.95), 'in turns: far nearer than the GPS course');
  check(some / all > 0.99, 'once learned it stays known');
  check(Math.max(...learned) < 60, 'learned within a minute of driving');
}
{
  const o = drive([[20, 12, 0], [600, 0, 0], [5, 6, 18], [20, 12, 0]], {seed: 3, drift: 0.05});
  check(part(o, 25, 620) === 1 && Math.max(...known(o, 25, 645).map(Math.abs)) < 6, 'ten minutes parked, a gyroscope that drifts 30 deg meanwhile: the heading stands');
}
{
  const o = drive([[25, 12, 0], [5, 0, 0], [12, -2.5, 0], [6, -2.5, 10], [5, 0, 0], [30, 12, 0]], {seed: 4});
  check(part(o, 25, 83) > 0.99 && Math.max(...known(o, 25, 83).map(Math.abs)) < 8, 'reversing: the heading stays the front\'s');
  const p = drive([[3, 0, 0], [20, -3, 0], [3, 0, 0], [40, 12, 0]], {seed: 5});
  check(part(p, 0, 26) === 0 && Math.max(...known(p, 26, 66).map(Math.abs)) < 8 && part(p, 45, 66) > 0.95, 'reversing first: nothing learned from it');
}
{
  const m = [10, 60, 5], o = drive([[60, 12, 0], [60, 12, 0]], {seed: 6, mountAt: [[0, ...m], [60, m[0] + 40, m[1], m[2]]]});
  const wrongFor = o.filter(x => x.t > 60 && x.err !== null && Math.abs(x.err) > 15).length / 50;
  check(wrongFor < 5 && part(o, 75, 120) === 1 && Math.max(...known(o, 75, 120).map(Math.abs)) < 8, `turned 40 deg in its mount: wrong for ${wrongFor.toFixed(1)} s, then learned again`);
  const q = drive([[60, 12, 0], [60, 12, 0]], {seed: 7, mountAt: [[0, ...m], [60, 200, 10, -30], [70, ...m]]});
  const bad = q.filter(x => x.t > 60 && x.err !== null && Math.abs(x.err) > 15).length / 50;
  check(bad < 0.2 && part(q, 90, 120) === 1, 'taken out of its mount and put back: no heading at once, then learned again');
}
{
  const o = drive([[30, 12, 0], [120, 12, 3], [20, 12, 0]], {seed: 8, drift: 0.05});
  check(Math.max(...known(o, 30, 170).map(Math.abs)) < 12, 'a roundabout for two minutes, no straight: it holds');
  const w = drive([[5, 0, 0], [120, 1.4, 0]], {seed: 9});
  check(part(w, 0, 125) === 0, 'at a walk: nothing learned');
}
{
  const G = new PhGyro();
  G.fix(90, 10, 1000, 1000);
  check(G.heading() === null, 'a fix before any reading');
}
console.log(fails ? fails + ' FAILED' : 'all passed');
process.exit(fails ? 1 : 0);
