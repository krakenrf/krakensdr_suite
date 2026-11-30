#!/usr/bin/env node
// SPDX-License-Identifier: MIT
// Checks that the station identity block (scripts/station-identity.js, the
// canonical copy) is embedded byte for byte in both web pages, and that the
// swatch ids the two receivers accept (the C++ lists between
// "STATION_SWATCH_IDS BEGIN" / "END") are the page's ids, in order, plus
// "none". docs/dev/station-identity.md. Run from the repo root:
//   node scripts/check-station-identity.js
// Exit status 0 = all equal; 1 = a difference (printed).
'use strict';
const fs = require('fs');
const path = require('path');

const root = path.resolve(__dirname, '..');
const BEGIN = '/* === STATION IDENTITY (shared) BEGIN ===';
const END = '/* === STATION IDENTITY (shared) END === */';

function block(file) {
  const t = fs.readFileSync(path.join(root, file), 'utf8');
  const a = t.indexOf(BEGIN), b = t.indexOf(END);
  if (a < 0 || b < 0 || b < a) return null;
  if (t.indexOf(BEGIN, a + 1) >= 0) return 'TWICE';
  return t.slice(a, b + END.length);
}

function cppIds(file) {
  const t = fs.readFileSync(path.join(root, file), 'utf8');
  const a = t.indexOf('STATION_SWATCH_IDS BEGIN'), b = t.indexOf('STATION_SWATCH_IDS END');
  if (a < 0 || b < 0 || b < a) return null;
  return (t.slice(a, b).match(/"([a-z0-9_-]+)"/g) || []).map(s => s.slice(1, -1));
}

let bad = 0;
const canon = block('scripts/station-identity.js');
if (!canon || canon === 'TWICE') { console.log('scripts/station-identity.js: no single block'); process.exit(1); }

for (const page of ['kraken_doa_v2/kraken_doa.html', 'heimdall_v2/index.html']) {
  const b = block(page);
  if (b === null) { console.log(page + ': block missing'); bad++; continue; }
  if (b === 'TWICE') { console.log(page + ': block embedded twice'); bad++; continue; }
  if (b !== canon) {
    const x = canon.split('\n'), y = b.split('\n');
    let i = 0; while (i < x.length && x[i] === y[i]) i++;
    console.log(page + ': differs from the canonical copy at block line ' + (i + 1));
    console.log('  canonical: ' + JSON.stringify(x[i]));
    console.log('  page     : ' + JSON.stringify(y[i]));
    bad++;
  } else console.log(page + ': identical');
}

const ids = ['none'].concat((canon.match(/\{id: '([a-z0-9_-]+)'/g) || []).map(s => s.slice(6, -1)));
// Each app has exactly one C++ list (in its src/ or include/ tree).
function walk(d, out) {
  if (!fs.existsSync(path.join(root, d))) return out;
  for (const e of fs.readdirSync(path.join(root, d), {withFileTypes: true})) {
    const p = d + '/' + e.name;
    if (e.isDirectory()) walk(p, out);
    else if (/\.(cpp|hpp|h)$/.test(e.name) && fs.readFileSync(path.join(root, p), 'utf8').indexOf('STATION_SWATCH_IDS BEGIN') >= 0) out.push(p);
  }
  return out;
}
const found = ['kraken_doa_v2', 'heimdall_v2'].map(app => walk(app + '/include', walk(app + '/src', [])));
['kraken_doa_v2', 'heimdall_v2'].forEach((app, i) => {
  if (found[i].length !== 1) { console.log(app + ': expected exactly one C++ STATION_SWATCH_IDS list, found ' + found[i].length + (found[i].length ? ' (' + found[i].join(', ') + ')' : '')); bad++; }
  else if (!cppIds(found[i][0]) || cppIds(found[i][0]).join(',') !== ids.join(',')) {
    console.log(found[i][0] + ': swatch ids differ\n  page: ' + ids.join(',') + '\n  C++ : ' + (cppIds(found[i][0]) || []).join(','));
    bad++;
  } else console.log(found[i][0] + ': swatch ids match (' + ids.length + ')');
});
process.exit(bad ? 1 : 0);
