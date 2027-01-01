/* === KPLOT (shared) BEGIN ===
 * KPlot: the line plots of both web pages on one canvas - axes, grid, traces,
 * min / max bands, pointer lines, drag zoom, legend. No library. The canonical
 * copy is scripts/kplot.js; kraken_doa_v2/kraken_doa.html and
 * heimdall_v2/index.html embed it byte for byte between the BEGIN / END lines
 * (scripts/check-kplot.js checks). Edit the canonical copy, then run
 * node scripts/check-kplot.js --write. docs/dev/kplot.md has the options.
 *
 * SPDX-License-Identifier: MIT - Copyright (c) 2026 KrakenRF Inc.
 * (MIT so that both the Source Available page and the GPL page can carry it.)
 */
var KPlot = (function () {
  'use strict';
  var FONT = '12px system-ui, -apple-system, "Segoe UI", Roboto, Arial, sans-serif';
  var PIECE = 48;   // points stroked at once
  var TIME_STEPS = [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 10800, 21600, 43200,
                    86400, 172800, 259200, 604800, 1209600, 2592000, 7776000, 15552000, 31536000];
  var CSS = '.kplot{position:relative}.kp-wrap{position:relative;user-select:none;-webkit-user-select:none}' +
    '.kp-wrap>canvas{display:block;position:absolute;left:0;top:0;width:100%;height:100%}' +
    '.kp-over{position:absolute}.kp-sel,.kp-cx,.kp-cy,.kp-pt{position:absolute;left:0;top:0;pointer-events:none;display:none}' +
    '.kp-sel{height:100%;background:color-mix(in srgb,var(--ac-l) 18%,transparent)}' +
    '.kp-cx{height:100%;border-left:1px dashed var(--t5)}.kp-cy{width:100%;border-top:1px dashed var(--t5)}' +
    '.kp-pt{border-radius:50%}' +
    '.kp-legend{display:flex;flex-wrap:wrap;justify-content:center;gap:2px 14px;padding:2px 0;font-size:12px;color:var(--t2)}' +
    '.kp-legend button{display:flex;align-items:center;gap:5px;margin:0;padding:3px 4px;border:0;background:none;color:inherit;font:inherit;font-weight:600;cursor:pointer}' +
    '.kp-legend button.off{opacity:.35}.kp-legend i{width:14px;height:3px;border-radius:2px}';

  function el(cls, parent) {
    var e = document.createElement('div');
    e.className = cls;
    parent.appendChild(e);
    return e;
  }
  function val(v, u) { return typeof v === 'function' ? v(u) : v; }
  // the first index whose x is >= v (xs ascending)
  function lower(xs, v) {
    var a = 0, b = xs.length;
    while (a < b) { var m = (a + b) >> 1; if (xs[m] < v) a = m + 1; else b = m; }
    return a;
  }
  // 1, 2 or 5 x 10^n (from 25 on also 2.5: no more decimals for it), at least min
  function niceStep(min) {
    var p = Math.pow(10, Math.floor(Math.log10(min))), m = min / p;
    return (m <= 1.0000001 ? 1 : m <= 2.0000001 ? 2 : m <= 2.5 && p >= 10 ? 2.5 : m <= 5.0000001 ? 5 : 10) * p;
  }
  function decimals(step) {
    for (var d = 0; d < 12; d++) { var s = step * Math.pow(10, d); if (Math.abs(s - Math.round(s)) < 1e-6 * s) return d; }
    return 12;
  }
  function linearTicks(lo, hi, step) {
    var out = [], a = Math.ceil(lo / step - 1e-6), b = Math.floor(hi / step + 1e-6);
    for (var k = a; k <= b && out.length < 500; k++) out.push(k * step);
    return out;
  }
  // on round local times, also over a daylight saving change
  function timeTicks(lo, hi, step) {
    var off = function (t) { return step < 3600 ? 0 : -new Date(t * 1000).getTimezoneOffset() * 60; };
    var out = [];
    for (var k = Math.floor((lo + off(lo)) / step); out.length < 500; k++) {
      var t = k * step - off(lo);
      t = k * step - off(t);
      if (t > hi) break;
      if (t >= lo) out.push(t);
    }
    return out;
  }

  // another zoom level or monitor: every plot at the new pixel density
  var live = new Set(), mq = null;
  function watchDpr() {
    if (mq) mq.removeEventListener('change', onDpr);
    mq = window.matchMedia('(resolution: ' + (window.devicePixelRatio || 1) + 'dppx)');
    mq.addEventListener('change', onDpr);
  }
  function onDpr() {
    watchDpr();
    live.forEach(function (u) { u.setSize({width: u.width, height: u.height}); });
  }

  function KPlot(opts, data, host) {
    if (!document.getElementById('kplot-css')) {
      var st = document.createElement('style');
      st.id = 'kplot-css';
      st.textContent = CSS;
      document.head.insertBefore(st, document.head.firstChild);   // (the page's own rules win)
    }
    var u = this, cur = opts.cursor || {};
    u.opts = opts;
    u.hooks = opts.hooks || {};
    u.series = opts.series.map(function (s) { return Object.assign({show: true}, s); });
    u.axes = (opts.axes || [{}, {}]).map(function (a) { return Object.assign({size: 50}, a); });
    u.padding = opts.padding || [17, 25, 0, 0];
    u.scales = {x: {min: 0, max: 1}, y: {min: 0, max: 1}};
    u.bbox = {left: 0, top: 0, width: 0, height: 0};
    u.cursor = {left: -10, top: -10, idx: null};
    u.root = el('kplot', host);
    u.wrap = el('kp-wrap', u.root);
    u.canvas = document.createElement('canvas');
    u.wrap.appendChild(u.canvas);
    u.ctx = u.canvas.getContext('2d');
    u.over = el('kp-over', u.wrap);
    u._back = document.createElement('canvas');   // axes, grid and labels: drawn again only when they change
    u._backKey = u._lastKey = '';
    u._dirty = false;
    u._dead = false;
    u._sel = el('kp-sel', u.over);
    if (cur.show !== false) u._pointer(cur);
    if (opts.legend && opts.legend.show) u._legend();
    u._layout(opts.width, opts.height);
    u.setData(data);
    u._paint();
    if (!live.size) watchDpr();
    live.add(u);
    u._fire('ready');
  }
  var P = KPlot.prototype;

  P._fire = function (name, a, b) {
    var h = this.hooks[name];
    if (h) for (var i = 0; i < h.length; i++) h[i](this, a, b);
  };
  // canvas pixels are whole device pixels, and the overlay lies exactly on the plot area
  P._layout = function (w, h) {
    var d = window.devicePixelRatio || 1, p = this.padding, b = this.bbox, r = Math.round, s = this.over.style;
    this.width = w; this.height = h; this.dpr = d;
    this.canvas.width = r(w * d); this.canvas.height = r(h * d);
    this.wrap.style.width = this.root.style.width = w + 'px';
    this.wrap.style.height = h + 'px';
    b.left = r((p[3] + this.axes[1].size) * d);
    b.top = r(p[0] * d);
    b.width = Math.max(1, r((w - p[1]) * d) - b.left);
    b.height = Math.max(1, r((h - p[2] - this.axes[0].size) * d) - b.top);
    s.left = b.left / d + 'px'; s.top = b.top / d + 'px';
    s.width = b.width / d + 'px'; s.height = b.height / d + 'px';
    this._backKey = this._lastKey = '';
  };
  P.setSize = function (size) {
    this._layout(size.width, size.height);
    this._later();
    this._fire('setSize');
  };
  // new data: x shows all of it (or its fixed range), y its range again
  P.setData = function (data) {
    this.data = data;
    var xs = data[0], n = xs ? xs.length : 0, sc = this.opts.scales || {}, rx = sc.x && val(sc.x.range, this);
    if (rx) this._range('x', rx[0], rx[1]);
    else if (n) this._range('x', xs[0], xs[n - 1]);
    if (!this._yFixed || typeof (sc.y && sc.y.range) === 'function') this._rangeY(sc.y && val(sc.y.range, this));
    this._later();
  };
  // y's own range function wins over the numbers given here
  P.setScale = function (key, r) {
    if (key === 'y') {
      var f = this.opts.scales && this.opts.scales.y && this.opts.scales.y.range;
      if (typeof f === 'function') this._rangeY(f(this));
      else { this._yFixed = true; this._range('y', r.min, r.max); }
    } else this._range('x', r.min, r.max);
    this._later();
  };
  P._range = function (key, lo, hi) {
    if (!(hi > lo)) { var c = isFinite(lo) ? lo : 0; lo = c - 0.5; hi = c + 0.5; }
    this.scales[key].min = lo; this.scales[key].max = hi;
  };
  P._rangeY = function (r) {
    if (r) { this._range('y', r[0], r[1]); return; }
    var lo = Infinity, hi = -Infinity;
    for (var s = 1; s < this.data.length; s++) {
      for (var i = 0, a = this.data[s]; i < a.length; i++) {
        var v = a[i];
        if (v !== null && v === v) { if (v < lo) lo = v; if (v > hi) hi = v; }
      }
    }
    var pad = (hi - lo) * 0.1;
    this._range('y', lo - pad, hi + pad);
  };
  // the scales change at once, the picture at the end of the caller's task
  // (several changes = one picture); batch() paints before it returns
  P._later = function () {
    if (this._dirty) return;
    this._dirty = true;
    var u = this;
    queueMicrotask(function () { if (u._dirty) u._paint(); });
  };
  P.redraw = function () { this._later(); };
  P.batch = function (fn) { fn(this); this._paint(); };

  // value <-> position: CSS pixels in the plot area, or canvas pixels
  P.valToPos = function (v, key, canvasPx) {
    var s = this.scales[key], b = this.bbox, f = (v - s.min) / (s.max - s.min);
    if (key === 'x') return canvasPx ? b.left + f * b.width : f * b.width / this.dpr;
    return canvasPx ? b.top + (1 - f) * b.height : (1 - f) * b.height / this.dpr;
  };
  P.posToVal = function (p, key) {
    var s = this.scales[key], b = this.bbox, f = p * this.dpr / (key === 'x' ? b.width : b.height);
    return s.min + (key === 'x' ? f : 1 - f) * (s.max - s.min);
  };

  P._ticks = function (i, ctx) {
    var a = this.axes[i], s = this.scales[i ? 'y' : 'x'], sx = this.opts.scales && this.opts.scales.x;
    var span = s.max - s.min, px = (i ? this.bbox.height : this.bbox.width) / this.dpr;
    var time = !i && !!(sx && sx.time), u = this;
    var space = a.space || (i ? 30 : 50), at, text, step, tries, w = 0;
    var label = function (v) { return a.values ? a.values(u, v) : v.map(function (x) { return x.toFixed(decimals(step)); }); };
    if (a.splits) {
      at = a.splits.filter(function (v) { return v >= s.min && v <= s.max; });
      at.forEach(function (v) { w = Math.max(w, ctx.measureText(label([v])[0]).width); });
      return {at: at, text: label(at), w: w};
    }
    for (tries = 0; tries < 6; tries++) {
      var min = Math.max(span * space / px, a.minStep || 0);
      step = time ? TIME_STEPS.find(function (t) { return t >= min; }) || 31536000 * Math.ceil(min / 31536000) : niceStep(min);
      at = time ? timeTicks(s.min, s.max, step) : linearTicks(s.min, s.max, step);
      text = label(at);
      if (i) break;
      // labels that would touch: fewer of them
      w = 0;
      for (var k = 0; k < text.length; k++) if (!k || text[k].length !== text[k - 1].length) w = Math.max(w, ctx.measureText(text[k]).width);
      var need = w / this.dpr + 8;
      if (text.length < 2 || need <= step / span * px) break;
      space = Math.max(need, step / span * px + 1);
    }
    return {at: at, text: text, w: w};
  };
  // axes, grid and labels onto ctx (lines as filled rectangles: whole pixels, and cheaper than strokes)
  P._drawAxes = function (ctx) {
    var b = this.bbox, d = this.dpr, W = this.canvas.width, lw = Math.max(1, Math.round(d)), off = lw >> 1;
    var tick = Math.round(6 * d), gap = 5 * d, bottom = b.top + b.height;
    for (var i = 0; i < 2; i++) {
      var a = this.axes[i], t, k, p, n, at = [];
      if (a._dpr !== d) {
        a._dpr = d;
        a._font = (a.font || FONT).replace(/([\d.]+)px/, function (m, v) { return v * d + 'px'; });
      }
      ctx.font = a._font;
      t = this._ticks(i, ctx);
      n = t.at.length;
      for (k = 0; k < n; k++) at.push(Math.round(this.valToPos(t.at[k], i ? 'y' : 'x', true)) - off);
      if (a.grid) {
        ctx.fillStyle = a.grid.stroke;
        for (k = 0; k < n; k++) if (i) ctx.fillRect(b.left, at[k], b.width, lw); else ctx.fillRect(at[k], b.top, lw, b.height);
      }
      if (a.ticks) {
        ctx.fillStyle = a.ticks.stroke;
        for (k = 0; k < n; k++) if (i) ctx.fillRect(b.left - tick, at[k], tick, lw); else ctx.fillRect(at[k], bottom, lw, tick);
      }
      ctx.fillStyle = a.stroke || '#888';
      ctx.textAlign = i ? 'right' : 'center';
      ctx.textBaseline = i ? 'middle' : 'top';
      for (k = 0; k < n; k++) {
        if (i) ctx.fillText(t.text[k], b.left - tick - gap, at[k] + off);
        else { p = t.w / 2; ctx.fillText(t.text[k], Math.min(Math.max(at[k] + off, p), W - p), bottom + tick + gap); }
      }
    }
  };
  // the picture under the traces. Kept in a canvas of its own once the same
  // axes are wanted twice; while the view moves they are drawn directly
  P._under = function () {
    var ctx = this.ctx, c = this._back, W = this.canvas.width, H = this.canvas.height, sx = this.scales.x, sy = this.scales.y;
    var key = [sx.min, sx.max, sy.min, sy.max].join();
    if (key !== this._backKey && key === this._lastKey) {
      c.width = W; c.height = H;   // (also clears it)
      this._drawAxes(c.getContext('2d'));
      this._backKey = key;
    }
    this._lastKey = key;
    if (key === this._backKey) {
      ctx.globalCompositeOperation = 'copy';   // (replaces the old picture: no clear first)
      ctx.drawImage(c, 0, 0);
      ctx.globalCompositeOperation = 'source-over';
    } else {
      ctx.clearRect(0, 0, W, H);
      this._drawAxes(ctx);
    }
  };

  // the trace from i0 to i1 as canvas pixels: u._pt = x, y, x, y ...; returns
  // its runs without a gap as [first point, last point, first index, last index].
  // More than two points a pixel: each pixel column's first, lowest and highest
  // (in the order they came) and last, so no peak is lost
  P._points = function (ys, i0, i1) {
    var xs = this.data[0], b = this.bbox, sx = this.scales.x, sy = this.scales.y, runs = [], n = 0;
    var kx = b.width / (sx.max - sx.min), ox = b.left - sx.min * kx;
    var ky = -b.height / (sy.max - sy.min), oy = b.top + b.height - sy.min * ky;
    var dense = i1 - i0 > 2 * b.width, run = null, i, x, y;
    if (!this._pt || this._pt.length < 2 * (i1 - i0 + 1)) this._pt = new Float32Array(2 * (i1 - i0 + 1) + 256);
    var pt = this._pt, col = NaN, lo = 0, hi = 0, loAt = 0, hiAt = 0, end = 0, first = 0;
    var put = function (px, py) { pt[n++] = px; pt[n++] = py; };
    var flush = function () {   // (the column's first point is in already)
      if (lo !== hi) {
        var a = loAt < hiAt ? lo : hi, z = loAt < hiAt ? hi : lo;
        if (a !== first) put(col, a);
        put(col, z);
        if (end !== z) put(col, end);
      }
      col = NaN;
    };
    for (i = i0; i <= i1; i++) {
      y = ys[i];
      if (y === null || y !== y || y === undefined) {
        if (run) { if (dense) flush(); run[1] = n / 2 - 1; run[3] = i - 1; run = null; }
        continue;
      }
      x = xs[i] * kx + ox; y = y * ky + oy;
      if (dense) {
        x = Math.round(x);
        if (x === col && run) {
          if (y < lo) { lo = y; loAt = i; } else if (y > hi) { hi = y; hiAt = i; }
          end = y;
          continue;
        }
        if (run) flush();
        col = x; first = lo = hi = end = y; loAt = hiAt = i;
      }
      if (!run) { run = [n / 2, 0, i, 0]; runs.push(run); }
      pt[n++] = x; pt[n++] = y;
    }
    if (run) { if (dense) flush(); run[1] = n / 2 - 1; run[3] = i1; }
    return runs;
  };
  P._paint = function () {
    this._dirty = false;
    if (this._dead) return;
    var ctx = this.ctx, b = this.bbox, u = this, xs = this.data[0], n = xs ? xs.length : 0;
    var sx = this.scales.x;
    this._under();
    if (n) {
      var i0 = Math.max(0, lower(xs, sx.min) - 1), i1 = Math.min(n - 1, lower(xs, sx.max));
      ctx.save();
      ctx.beginPath();
      var m = Math.ceil(1.5 * this.dpr);   // (a line along the edge keeps its full width)
      ctx.rect(b.left, b.top - m, b.width, b.height + 2 * m);
      ctx.clip();
      ctx.lineJoin = 'round';
      (this.opts.bands || []).forEach(function (bd) { u._band(ctx, bd, i0, i1); });
      for (var s = 1; s < this.series.length; s++) if (this.series[s].show && this.data[s]) this._trace(ctx, s, i0, i1);
      ctx.restore();
    }
    this._fire('draw');
    if (this._move && this.cursor.left >= 0) this._move();
  };
  P._band = function (ctx, bd, i0, i1) {
    var hi = this.data[bd.series[0]], lo = this.data[bd.series[1]], xs = this.data[0], i, j, run = false;
    ctx.beginPath();
    for (i = i0; i <= i1 + 1; i++) {
      var ok = i <= i1 && hi[i] !== null && lo[i] !== null;
      if (ok && !run) { run = true; j = i; }
      if (ok) ctx[i === j ? 'moveTo' : 'lineTo'](this.valToPos(xs[i], 'x', true), this.valToPos(hi[i], 'y', true));
      else if (run) {
        for (var k = i - 1; k >= j; k--) ctx.lineTo(this.valToPos(xs[k], 'x', true), this.valToPos(lo[k], 'y', true));
        ctx.closePath();
        run = false;
      }
    }
    ctx.fillStyle = bd.fill;
    ctx.fill();
  };
  P._trace = function (ctx, s, i0, i1) {
    var se = this.series[s], ys = this.data[s], xs = this.data[0], d = this.dpr, stroke = val(se.stroke, this);
    if (!stroke || stroke === 'transparent') return;
    var runs = this._points(ys, i0, i1), pt = this._pt, lone = [], k, q, e, r0;
    if (se.fill) {   // down to 0 (or the plot's edge)
      var y0 = Math.min(Math.max(this.valToPos(0, 'y', true), this.bbox.top), this.bbox.top + this.bbox.height);
      ctx.beginPath();
      for (k = 0; k < runs.length; k++) {
        r0 = runs[k];
        ctx.moveTo(pt[2 * r0[0]], y0);
        for (q = r0[0]; q <= r0[1]; q++) ctx.lineTo(pt[2 * q], pt[2 * q + 1]);
        ctx.lineTo(pt[2 * r0[1]], y0);
        ctx.closePath();
      }
      ctx.fillStyle = se.fill;
      ctx.fill();
    }
    // stroked in short pieces: one path over the whole width takes the browser
    // twice as long. A piece starts one segment early, so its join is drawn
    ctx.strokeStyle = stroke;
    ctx.lineWidth = (se.width || 1) * d;
    for (k = 0; k < runs.length; k++) {
      r0 = runs[k];
      if (r0[2] === r0[3]) { lone.push(r0[2]); continue; }
      for (q = r0[0]; q < r0[1]; q = e) {
        e = Math.min(r0[1], q + PIECE);
        ctx.beginPath();
        for (var g = Math.max(r0[0], q - 1); g <= e; g++) ctx.lineTo(pt[2 * g], pt[2 * g + 1]);
        ctx.stroke();
      }
    }
    // dots: on every point where they have room, else only on one without neighbours
    var p = se.points || {}, r = (p.size || 4) * d / 2, i, all = [];
    var room = i1 > i0 && (xs[i1] - xs[i0]) / (i1 - i0) / (this.scales.x.max - this.scales.x.min) * this.bbox.width;
    if (p.show === true || (p.show !== false && room >= 6 * r)) { for (i = i0; i <= i1; i++) all.push(i); } else all = lone;
    if (!all.length) return;
    ctx.beginPath();
    for (i = 0; i < all.length; i++) {
      var v = ys[all[i]];
      if (v === null || v !== v || v === undefined) continue;
      var x = this.valToPos(xs[all[i]], 'x', true), y = this.valToPos(v, 'y', true);
      ctx.moveTo(x + r, y);
      ctx.arc(x, y, r, 0, 2 * Math.PI);
    }
    ctx.fillStyle = p.fill || stroke;
    ctx.fill();
  };

  // the pointer's lines, a dot on each trace, and (cursor.drag.x) the zoom by dragging
  P._pointer = function (cur) {
    var u = this, over = this.over, c = this.cursor, drag = cur.drag && cur.drag.x, from = null;
    var cx = cur.x === false ? null : el('kp-cx', over), cy = cur.y === false ? null : el('kp-cy', over);
    var size = (cur.points && cur.points.size) || 6, sel = this._sel;
    var dots = this.series.map(function (s, i) {
      if (!i || s.stroke === 'transparent') return null;
      var e = el('kp-pt', over);
      e.style.width = e.style.height = size + 'px';
      return e;
    });
    var at = function (e, x, y) {
      e.style.display = 'block';
      e.style.transform = 'translate(' + x + 'px,' + y + 'px)';
    };
    var hide = function () {
      [cx, cy].concat(dots).forEach(function (e) { if (e) e.style.display = 'none'; });
      c.left = c.top = -10; c.idx = null;
      u._fire('setCursor');
    };
    u._move = function () {
      var xs = u.data[0], v = u.posToVal(c.left, 'x'), i = xs && xs.length ? lower(xs, v) : -1;
      if (i >= 0) { if (i === xs.length || (i > 0 && v - xs[i - 1] < xs[i] - v)) i--; }
      c.idx = i >= 0 ? i : null;
      if (cx) at(cx, Math.round(c.left), 0);
      if (cy) at(cy, 0, Math.round(c.top));
      for (var s = 1; s < dots.length; s++) {
        var e = dots[s], y = i >= 0 && u.data[s] ? u.data[s][i] : null;
        if (!e) continue;
        if (y === null || y !== y || y === undefined || !u.series[s].show || xs[i] < u.scales.x.min || xs[i] > u.scales.x.max ||
            y < u.scales.y.min || y > u.scales.y.max) { e.style.display = 'none'; continue; }
        e.style.background = (cur.points && cur.points.fill) || val(u.series[s].stroke, u);
        at(e, u.valToPos(xs[i], 'x') - size / 2, u.valToPos(y, 'y') - size / 2);
      }
      u._fire('setCursor');
    };
    var place = function (e) {
      var r = over.getBoundingClientRect(), w = u.bbox.width / u.dpr, h = u.bbox.height / u.dpr;
      // (r: on screen, also inside a CSS zoom; the plot's own pixels are w x h)
      c.left = Math.min(Math.max((e.clientX - r.left) * w / (r.width || 1), 0), w);
      c.top = Math.min(Math.max((e.clientY - r.top) * h / (r.height || 1), 0), h);
      u._move();
    };
    over.addEventListener('mousemove', function (e) { if (from === null) place(e); });
    over.addEventListener('mouseleave', function () { if (from === null) hide(); });
    if (!drag) return;
    var moved = function (e) {
      place(e);
      sel.style.display = 'block';
      sel.style.transform = 'translateX(' + Math.min(from, c.left) + 'px)';
      sel.style.width = Math.abs(c.left - from) + 'px';
    };
    var up = function (e) {
      document.removeEventListener('mousemove', moved);
      document.removeEventListener('mouseup', up);
      place(e);
      var a = u.posToVal(Math.min(from, c.left), 'x'), b = u.posToVal(Math.max(from, c.left), 'x'), far = Math.abs(c.left - from) >= 4;
      from = null;
      sel.style.display = 'none';
      if (!over.contains(e.target)) hide();
      if (far && !u._dead) { u.setScale('x', {min: a, max: b}); u._fire('zoom', a, b); }
    };
    over.addEventListener('mousedown', function (e) {
      if (e.button !== 0 || from !== null) return;
      place(e);
      from = c.left;
      document.addEventListener('mousemove', moved);
      document.addEventListener('mouseup', up);
    });
  };
  // the traces' names; a click hides and shows one
  P._legend = function () {
    var u = this, box = el('kp-legend', this.root);
    this.series.forEach(function (s, i) {
      if (!i) return;
      var b = document.createElement('button'), m = document.createElement('i');
      b.type = 'button';
      m.style.background = val(s.stroke, u);
      b.appendChild(m);
      b.appendChild(document.createTextNode(s.label || ''));
      b.setAttribute('aria-pressed', 'true');
      b.addEventListener('click', function () {
        s.show = !s.show;
        b.classList.toggle('off', !s.show);
        b.setAttribute('aria-pressed', String(s.show));
        u._later();
      });
      box.appendChild(b);
    });
  };
  P.destroy = function () {
    this._dead = true;
    live.delete(this);
    this.root.remove();
  };
  return KPlot;
})();
/* === KPLOT (shared) END === */
