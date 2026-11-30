/* === STATION IDENTITY (shared) BEGIN ===
 * Station identity: which receiver this browser tab belongs to - the tab title,
 * the favicon (the station's swatch with a "K"), and the swatch drawn on the
 * page's badge and band. The canonical copy is scripts/station-identity.js;
 * kraken_doa_v2/kraken_doa.html and heimdall_v2/index.html embed it byte for
 * byte between the BEGIN / END lines (scripts/check-station-identity.js
 * checks). Edit the canonical copy, then paste it into both pages.
 * docs/dev/station-identity.md has the design and the wire contract.
 *
 * SPDX-License-Identifier: MIT - Copyright (c) 2026 KrakenRF Inc.
 * (MIT so that both the Source Available page and the GPL page can carry it.)
 *
 * Swatch ids are the wire values (STATION_COLOR:<id>, heimdall's
 * set_station_identity "color"); "none" = no colour (the page as it was).
 * Never rename or reuse an id: it is saved on receivers. New ones go at the end.
 * c: the colours, c[0] the base; p: the pattern; ink / halo: the K's colours.
 */
var STN_NONE = 'none';
var STN_DEFAULT_CALLSIGN = 'KrakenSDR';
var STN_SWATCHES = [
  {id: 'red',     name: 'Red',     p: 'solid',   c: ['#d6453d'],            ink: '#ffffff', halo: '#4a0f0b'},
  {id: 'orange',  name: 'Orange',  p: 'solid',   c: ['#e67a22'],            ink: '#1a1206', halo: '#ffd9b0'},
  {id: 'yellow',  name: 'Yellow',  p: 'solid',   c: ['#f0c419'],            ink: '#1a1606', halo: '#fff3c0'},
  {id: 'lime',    name: 'Lime',    p: 'solid',   c: ['#9bcf3a'],            ink: '#121a06', halo: '#e4f6c2'},
  {id: 'green',   name: 'Green',   p: 'solid',   c: ['#2e9b4f'],            ink: '#ffffff', halo: '#0b3318'},
  {id: 'teal',    name: 'Teal',    p: 'solid',   c: ['#129c94'],            ink: '#ffffff', halo: '#053532'},
  {id: 'sky',     name: 'Sky',     p: 'solid',   c: ['#3db7ea'],            ink: '#06141a', halo: '#c8ecfb'},
  {id: 'blue',    name: 'Blue',    p: 'solid',   c: ['#2f62d8'],            ink: '#ffffff', halo: '#0c1d4a'},
  {id: 'purple',  name: 'Purple',  p: 'solid',   c: ['#7b4fd0'],            ink: '#ffffff', halo: '#24124a'},
  {id: 'magenta', name: 'Magenta', p: 'solid',   c: ['#c63fa9'],            ink: '#ffffff', halo: '#45103a'},
  {id: 'hazard',  name: 'Hazard stripes', p: 'diag',    c: ['#f0c419', '#1a1a1a'], ink: '#ffffff', halo: '#000000'},
  {id: 'candy',   name: 'Candy stripes',  p: 'diag',    c: ['#d6453d', '#f4f4f4'], ink: '#ffffff', halo: '#4a0f0b'},
  {id: 'checker', name: 'Blue checker',   p: 'checker', c: ['#2f62d8', '#f4f4f4'], ink: '#ffffff', halo: '#0c1d4a'},
  {id: 'dots',    name: 'Green dots',     p: 'dots',    c: ['#2e9b4f', '#f4f4f4'], ink: '#ffffff', halo: '#0b3318'},
  {id: 'bars',    name: 'Orange bars',    p: 'vbars',   c: ['#e67a22', '#1a1a1a'], ink: '#ffffff', halo: '#000000'},
  {id: 'grid',    name: 'Sky grid',       p: 'grid',    c: ['#3db7ea', '#10233d'], ink: '#ffffff', halo: '#10233d'}
];
// The favicon with no colour: the palette's header surface and accent (--s4, --ac)
var STN_NONE_FAV = {id: STN_NONE, name: 'None', p: 'solid', c: ['#1f252d'], ink: '#48a0f4', halo: '#0b0f14'};

function stnSwatch(id) {
  for (var i = 0; i < STN_SWATCHES.length; i++) if (STN_SWATCHES[i].id === id) return STN_SWATCHES[i];
  return null;   // "none" or unknown: no colour
}
function stnValidId(id) { return id === STN_NONE || stnSwatch(id) !== null; }

// Which colour (index into sw.c) covers point (x, y) of a pattern with period u
// pixels. Every pattern repeats every u pixels in x and y, so a u x u tile
// repeats seamlessly (stnTileURL).
function stnPatternAt(p, x, y, u) {
  var m = function (a) { a = a % u; return a < 0 ? a + u : a; };
  if (p === 'diag') return m(x + y) < u / 2 ? 0 : 1;
  if (p === 'vbars') return m(x) < u / 2 ? 0 : 1;
  if (p === 'checker') return ((m(x) < u / 2) !== (m(y) < u / 2)) ? 1 : 0;
  if (p === 'dots') { var dx = m(x) - u / 2, dy = m(y) - u / 2; return dx * dx + dy * dy < (0.27 * u) * (0.27 * u) ? 1 : 0; }
  if (p === 'grid') return (m(x) < 0.2 * u || m(y) < 0.2 * u) ? 1 : 0;
  return 0;
}
function stnHexRgb(h) { return [parseInt(h.substr(1, 2), 16), parseInt(h.substr(3, 2), 16), parseInt(h.substr(5, 2), 16)]; }

// Paints the swatch over w x h pixels of ctx at (0, 0), period u px, 4 x 4
// supersampled (soft edges at any size).
function stnPaint(ctx, sw, w, h, u) {
  var img = ctx.createImageData(w, h), d = img.data, cols = sw.c.map(stnHexRgb), S = 4;
  for (var y = 0; y < h; y++) for (var x = 0; x < w; x++) {
    var r = 0, g = 0, b = 0;
    for (var sy = 0; sy < S; sy++) for (var sx = 0; sx < S; sx++) {
      var c = cols[stnPatternAt(sw.p, x + (sx + 0.5) / S, y + (sy + 0.5) / S, u)] || cols[0];
      r += c[0]; g += c[1]; b += c[2];
    }
    var o = (y * w + x) * 4;
    d[o] = r / (S * S); d[o + 1] = g / (S * S); d[o + 2] = b / (S * S); d[o + 3] = 255;
  }
  ctx.putImageData(img, 0, 0);
}
function stnCanvas(w, h) { var c = document.createElement('canvas'); c.width = w; c.height = h; return c; }

// A u x u tile of the swatch as a data URL, for a CSS background that repeats
// (the badge's chip, the band). '' for "none".
var stnTileCache = {};
function stnTileURL(id, u) {
  var sw = stnSwatch(id); if (!sw) return '';
  var k = id + '/' + u; if (stnTileCache[k]) return stnTileCache[k];
  var cv = stnCanvas(u, u); stnPaint(cv.getContext('2d'), sw, u, u, u);
  return (stnTileCache[k] = cv.toDataURL('image/png'));
}

// The favicon: a rounded square of the swatch (four pattern periods across)
// with a "K" drawn as strokes (no font: the same on every system), the ink
// over an even halo so it reads on both colours of a pattern. 64 x 64 PNG.
// The K is a mask: three strokes clipped to the letter's height (flat ends),
// the arm and leg running into the stem; the halo is that mask stamped in a
// 3 px ring around itself.
function stnKMask(N) {
  var m = stnCanvas(N, N), c = m.getContext('2d');
  c.beginPath(); c.rect(0, 10, N, 44); c.clip();
  c.lineCap = 'butt'; c.lineWidth = 9; c.strokeStyle = '#000';
  c.beginPath();
  c.moveTo(21, 10); c.lineTo(21, 54);                  // the stem
  c.moveTo(51.5, 4.4); c.lineTo(21, 33);               // the arm, into the stem
  c.moveTo(29.4, 25.5); c.lineTo(50.4, 59.6);          // the leg, from the arm
  c.stroke();
  return m;
}
function stnTint(mask, col) {
  var t = stnCanvas(mask.width, mask.height), c = t.getContext('2d');
  c.drawImage(mask, 0, 0); c.globalCompositeOperation = 'source-in'; c.fillStyle = col; c.fillRect(0, 0, t.width, t.height);
  return t;
}
function stnFaviconURL(id) {
  var sw = stnSwatch(id) || STN_NONE_FAV, N = 64, R = 13;
  var cv = stnCanvas(N, N), ctx = cv.getContext('2d');
  var fill = stnCanvas(N, N); stnPaint(fill.getContext('2d'), sw, N, N, N / 4);
  ctx.beginPath();
  ctx.moveTo(R, 0); ctx.arcTo(N, 0, N, N, R); ctx.arcTo(N, N, 0, N, R); ctx.arcTo(0, N, 0, 0, R); ctx.arcTo(0, 0, N, 0, R);
  ctx.closePath(); ctx.save(); ctx.clip(); ctx.drawImage(fill, 0, 0); ctx.restore();
  var mask = stnKMask(N), halo = stnTint(mask, sw.halo);
  for (var a = 0; a < 24; a++) ctx.drawImage(halo, 3 * Math.cos(a * Math.PI / 12), 3 * Math.sin(a * Math.PI / 12));
  ctx.drawImage(stnTint(mask, sw.ink), 0, 0);
  return cv.toDataURL('image/png');
}

// The name a tab shows: the callsign, or - while it is empty or still the
// default - the host name, so tabs of two unconfigured stations still differ.
function stnDisplayName(callsign, host) {
  var s = String(callsign == null ? '' : callsign).replace(/[\u0000-\u001f\u007f]/g, '').trim();
  if (s === '' || s === STN_DEFAULT_CALLSIGN) s = String(host || '').trim() || STN_DEFAULT_CALLSIGN;
  return s;
}

// Sets the tab title ("<name> · <app>") and the favicon. Only touches the
// <link rel="icon" id="stn-favicon"> when the swatch changed (a favicon
// write can flicker the tab).
var stnHeadLast = {title: null, fav: null};
function stnApplyHead(callsign, id, app) {
  var t = stnDisplayName(callsign, location.hostname) + ' · ' + app;
  if (t !== stnHeadLast.title) { document.title = t; stnHeadLast.title = t; }
  var fid = stnValidId(id) ? id : STN_NONE;
  if (fid !== stnHeadLast.fav) {
    var l = document.getElementById('stn-favicon');
    if (!l) { l = document.createElement('link'); l.id = 'stn-favicon'; l.rel = 'icon'; document.head.appendChild(l); }
    l.type = 'image/png'; l.href = stnFaviconURL(fid); stnHeadLast.fav = fid;
  }
}

// The last identity this page saw, kept per page origin, so a reload has the
// right title and icon before the receiver answers. A cache only: the
// receiver's setting always wins when it arrives.
function stnCacheLoad(key) {
  try { var o = JSON.parse(localStorage.getItem(key) || 'null'); if (o && typeof o === 'object') return o; } catch (e) {}
  return null;
}
function stnCacheSave(key, callsign, id) {
  try { localStorage.setItem(key, JSON.stringify({callsign: String(callsign || ''), color: stnValidId(id) ? id : STN_NONE})); } catch (e) {}
}
/* === STATION IDENTITY (shared) END === */
