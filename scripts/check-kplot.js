#!/usr/bin/env node
// SPDX-License-Identifier: MIT
// Checks that the plot block (scripts/kplot.js, the canonical copy) is embedded
// byte for byte in both web pages. docs/dev/kplot.md. Run from anywhere:
//   node scripts/check-kplot.js            (exit status 0 = equal, 1 = a difference)
//   node scripts/check-kplot.js --write    (copies the canonical block into both pages)
'use strict';
const fs = require('fs');
const path = require('path');

const root = path.resolve(__dirname, '..');
const BEGIN = '/* === KPLOT (shared) BEGIN ===';
const END = '/* === KPLOT (shared) END === */';
const write = process.argv.includes('--write');

function find(file) {
  const t = fs.readFileSync(path.join(root, file), 'utf8');
  const a = t.indexOf(BEGIN), b = t.indexOf(END);
  if (a < 0 || b < a || t.indexOf(BEGIN, a + 1) >= 0) return null;
  return {t, a, b: b + END.length, block: t.slice(a, b + END.length)};
}

const canon = find('scripts/kplot.js');
if (!canon) { console.log('scripts/kplot.js: no single block'); process.exit(1); }
let bad = 0;
for (const page of ['kraken_doa_v2/kraken_doa.html', 'heimdall_v2/index.html']) {
  const p = find(page);
  if (!p) { console.log(page + ': no single block'); bad++; continue; }
  if (p.block === canon.block) { console.log(page + ': identical'); continue; }
  if (write) {
    fs.writeFileSync(path.join(root, page), p.t.slice(0, p.a) + canon.block + p.t.slice(p.b));
    console.log(page + ': updated');
    continue;
  }
  const x = canon.block.split('\n'), y = p.block.split('\n');
  let i = 0;
  while (i < x.length && x[i] === y[i]) i++;
  console.log(page + ': differs from the canonical copy at block line ' + (i + 1) + ' (node scripts/check-kplot.js --write copies it)');
  bad++;
}
process.exit(bad ? 1 : 0);
