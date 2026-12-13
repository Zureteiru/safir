#!/usr/bin/env node
// Checks build_hook_scripts.js's character-table patches: for every MAGES script and every
// Atlus charset, the original and the patched createTable + decoder give the same text for
// every code 0..0xFFFF (and a few 4-byte codes).
//
//   node check_char_tables.js <0xDC00 scripts checkout>
'use strict';
const fs = require('fs');
const path = require('path');
const babel = require('@babel/core');
const { patchCharTables } = require('./build_hook_scripts.js');

const srcDir = process.argv[2];
if (!srcDir) { console.error('usage: check_char_tables.js SCRIPTS_DIR'); process.exit(2); }

// Top-level function declarations of a source, as one block of code.
function functions(src) {
  const ast = babel.parseSync(src, { sourceType: 'script', babelrc: false, configFile: false });
  return ast.program.body.filter((n) => n.type === 'FunctionDeclaration').map((n) => src.slice(n.start, n.end)).join('\n');
}

function decoder(scriptSrc, libSrc, decodeName, type, after) {
  const code = functions(libSrc) + '\n' + functions(scriptSrc) + '\n' +
    'const table = createTable(' + JSON.stringify(type) + ');\n' + (after || '') +
    'return (c) => ' + decodeName + '(c, table);';
  return new Function('ptr', 'globalThis', code)((v) => '0x' + v.toString(16), {});
}

function same(a, b, label) {
  const codes = [];
  for (let c = 0; c <= 0xFFFF; c++) codes.push(c);
  codes.push(0x10000, 0x18080, 0xFFFFFFFF);
  let bad = 0;
  for (const c of codes) {
    if (a(c) !== b(c)) { if (bad++ < 3) console.error(label + ': 0x' + c.toString(16) + ' ' + a(c) + ' != ' + b(c)); }
  }
  console.log((bad ? 'FAIL ' : 'ok   ') + label + (bad ? ' (' + bad + ' codes differ)' : ''));
  return bad === 0;
}

const read = (f) => fs.readFileSync(path.join(srcDir, f), 'utf8').replace(/\r\n/g, '\n');
let ok = true;
let n = 0;

const mages = read('libPCMAGES.js');
const magesP = patchCharTables(mages, 'libPCMAGES.js');
if (magesP === mages) { console.error('FAIL libPCMAGES.js not patched'); ok = false; }
for (const f of fs.readdirSync(srcDir).filter((x) => /^NS_.*MAGES.*\.js$/.test(x)).sort()) {
  const s = read(f);
  const p = patchCharTables(s, f);
  if (p === s) continue; // no charset loop (own decoder)
  n++;
  ok = same(decoder(s, mages, 'mages_decode'), decoder(p, magesP, 'mages_decode'), f) && ok;
}

const atlus = read('libPCAtlus.js');
const atlusP = patchCharTables(atlus, 'libPCAtlus.js');
if (atlusP === atlus) { console.error('FAIL libPCAtlus.js not patched'); ok = false; }
for (const t of ['P3P', 'P4G', 'P5R']) {
  n++;
  const after = "table[0xa] = ' ';\n";
  ok = same(decoder('', atlus, 'atlus_decode', t, after), decoder('', atlusP, 'atlus_decode', t, after), 'libPCAtlus ' + t) && ok;
}
console.log(n + ' tables checked: ' + (ok ? 'PASS' : 'FAIL'));
process.exit(ok ? 0 : 1);
