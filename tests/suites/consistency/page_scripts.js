// node page_scripts.js PAGE...: every script and every on...="" handler of the pages parses, and the
// functions the handlers call exist. One PASS / FAIL line per page.
'use strict';
const fs = require('fs'), path = require('path'), vm = require('vm');
const KEYWORDS = new Set(['if', 'for', 'while', 'switch', 'return', 'function', 'typeof', 'catch', 'new', 'void', 'delete']);
let bad = 0;
for (const page of process.argv.slice(2)) {
  const html = fs.readFileSync(page, 'utf8'), wrong = [];
  const lineOf = i => html.slice(0, i).split('\n').length;
  const scripts = [];
  const markup = html.replace(/<!--[\s\S]*?-->/g, c => c.replace(/[^\n]/g, ' '))
    .replace(/<script\b([^>]*)>([\s\S]*?)<\/script>/g, (all, attrs, code, at) => {
      if (!/\bsrc=/.test(attrs) && (!/\btype=/.test(attrs) || /type="?(text|application)\/javascript/.test(attrs)))
        scripts.push([code, lineOf(at)]);
      return all.replace(/[^\n]/g, ' ');
    });
  for (const [code, line] of scripts) {
    try { new vm.Script(code, {filename: path.basename(page), lineOffset: line - 1}); }
    catch (e) { wrong.push(String(e.stack).split('\n')[0] + ': ' + e.message); }
  }
  const all = scripts.map(s => s[0]).join('\n');
  let handlers = 0;
  for (const m of markup.matchAll(/\son[a-z]+="([^"]*)"/g)) {
    const code = m[1].replace(/&quot;/g, '"').replace(/&#39;/g, "'").replace(/&lt;/g, '<').replace(/&gt;/g, '>').replace(/&amp;/g, '&');
    handlers++;
    try { new Function('event', code); }
    catch (e) { wrong.push('line ' + lineOf(m.index) + ', handler ' + code.slice(0, 80) + ': ' + e.message); continue; }
    for (const c of code.replace(/'[^']*'/g, "''").matchAll(/(^|[^.\w$])([A-Za-z_$][\w$]*)\s*\(/g)) {
      const f = c[2], esc = f.replace(/\$/g, '\\$');
      if (KEYWORDS.has(f) || f in globalThis) continue;
      if (!new RegExp('(function\\s+|window\\.|(const|let|var)\\s+|,\\s*)' + esc + '\\s*[(=,;]').test(all))
        wrong.push('line ' + lineOf(m.index) + ': its handler calls ' + f + '(), which is not in the scripts');
    }
  }
  if (!scripts.length) wrong.push('no script found');
  if (wrong.length) { bad++; console.log('FAIL page scripts ' + path.basename(page) + ': ' + wrong.slice(0, 5).join('; ')); }
  else console.log('PASS page scripts ' + path.basename(page) + ' (' + scripts.length + ' scripts, ' + handlers + ' handlers)');
}
process.exit(bad ? 1 : 0);
