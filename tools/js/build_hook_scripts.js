#!/usr/bin/env node
// Builds assets/hooks/ from 0xDC00/scripts (MIT): every Switch script (NS_*.js) and the helper
// libraries they require, converted to ES5 for MicroQuickJS, plus _prelude.js and index.txt.
//
//   cd tools/js && npm ci
//   node build_hook_scripts.js <scripts checkout> [out dir, default ../../assets/hooks] [commit]
//          [--luna <LunaTranslator checkout> <its commit>]
//
// --luna adds scripts for the titles and game versions 0xDC00 has none for, from LunaHook's Switch
// table (lunahook_import.js and lunahook_ports.js; src/NativeImpl/LunaHook/LunaHook/emulators/
// yuzu_1.cpp in the checkout).
//
// Get the scripts with: git clone https://github.com/0xDC00/scripts && git -C scripts checkout <commit>
// The commit Safir ships is in assets/hooks/index.txt.
'use strict';
const fs = require('fs');
const path = require('path');
const babel = require('@babel/core');


// LunaHook's MAGES character tables, in its checkout.
const CHARSETS = 'src/NativeImpl/LunaHook/LunaHook/resource/mages';

// Libraries the Switch scripts require (libYuzu is replaced by the prelude).
const LIBS = ['libPCMAGES.js', 'libPCAtlus.js', 'libHelperEncoding.js'];

// MicroQuickJS arrays cannot have holes: an empty `[]` that is only indexed and written by
// key (a character table) becomes `{}`. It runs for...of only over arrays: every source is
// wrapped in __iter() (prelude).
function safirPasses({ types: t }) {
  return { visitor: {
    VariableDeclarator(p) {
      const init = p.node.init;
      if (!init || !t.isArrayExpression(init) || init.elements.length || !t.isIdentifier(p.node.id)) return;
      const b = p.scope.getBinding(p.node.id.name);
      if (!b) return;
      const tableLike = b.referencePaths.every((r) => {
        const m = r.parentPath;
        if (m.isMemberExpression() && m.node.object === r.node) return m.node.computed;
        return !(m.isSpreadElement() || m.isForOfStatement());
      });
      const indexedWrite = b.referencePaths.some((r) => {
        const m = r.parentPath;
        return m.isMemberExpression() && m.node.computed && m.parentPath.isAssignmentExpression() &&
               m.parentPath.node.left === m.node;
      });
      if (tableLike && indexedWrite) p.get('init').replaceWith(t.objectExpression([]));
    },
    // 'a' + 'b' + ... (charset tables written line by line) becomes one literal at build time:
    // each piece and each partial sum would otherwise be a string in the script arena.
    BinaryExpression: { exit(p) {
      const n = p.node;
      if (n.operator === '+' && t.isStringLiteral(n.left) && t.isStringLiteral(n.right)) {
        p.replaceWith(t.stringLiteral(n.left.value + n.right.value));
      }
    } },
    ForOfStatement(p) {
      const r = p.node.right;
      if (t.isCallExpression(r) && t.isIdentifier(r.callee, { name: '__iter' })) return;
      p.get('right').replaceWith(t.callExpression(t.identifier('__iter'), [r]));
    },
    // Catch variables are plain variables in MicroQuickJS: two `catch (e)` in one function
    // clash. Give each its own name.
    CatchClause(p) {
      const param = p.node.param;
      if (!t.isIdentifier(param)) return;
      p.scope.rename(param.name, p.scope.generateUid(param.name));
    },
  } };
}

// Character tables. MAGES scripts (with libPCMAGES) and libPCAtlus copy a charset string of
// about 7,000 characters into a table, one key per character: more than the 160 KB script
// arena holds. The loop becomes `table['__cs'] = charset` and the decoder finds the character
// in the string from the code (the loop's mapping turned around). Same text for every code:
// tools/js/check_char_tables.js compares both tables over 0..0xFFFF.
const CHAR_TABLE_PATCHES = [
  { // NS_*_MAGES_*.js: charCode = swap16(0x8000 + i), written after the compound chars.
    file: /MAGES/,
    from: /for \(let i = 0; i < charset\.length; i\+\+\) \{[^{}]*?table\[charCode\] = charset\[i\];\s*\}/,
    to: "table['__cs'] = charset; // Safir: looked up in mages_decode (libPCMAGES)",
  },
  { // libPCMAGES.js: the charset is written last, so it wins over the compound chars.
    file: /^libPCMAGES\.js$/,
    from: /const c = table\[charCode\];[^\n]*\n(\s*)if \(c\) return c;/,
    to: "const cs = table['__cs'];\n$1if (cs && charCode <= 0xFFFF) {\n$1    const k = (((charCode & 0xFF) << 8) | (charCode >> 8)) - 0x8000;\n" +
        "$1    if (k >= 0 && k < cs.length && cs[k]) return cs[k];\n$1}\n$1const c = table[charCode];\n$1if (c) return c;",
  },
  { // libPCAtlus.js: multi-byte glyphs, code = secondByte << 8 | (0x80 | tableIndex).
    file: /^libPCAtlus\.js$/,
    from: /for \(let charIndex = 0x20; charIndex < charset\.length; charIndex\+\+\) \{[^{}]*?table\[charCode\] = charset\[charIndex\];\s*\}/,
    to: "table['__cs'] = charset; // Safir: looked up in atlus_decode",
  },
  { // libPCAtlus.js: own keys first (scripts set table[0xa] after createTable).
    file: /^libPCAtlus\.js$/,
    from: /const c = table\[charCode\];\n(\s*)return c !== undefined \? c :/,
    to: "const c = table[charCode];\n$1if (c !== undefined) return c;\n$1const cs = table['__cs'];\n" +
        "$1if (cs && charCode <= 0xFFFF && (charCode & 0x80) && (charCode >> 8) >= 0x80) {\n" +
        "$1    const ci = (charCode & 0x7F) * 0x80 + (charCode >> 8) - 0x60;\n$1    if (ci >= 0x20 && ci < cs.length) return cs[ci];\n$1}\n$1return",
  },
];

function patchCharTables(src, name) {
  for (const p of CHAR_TABLE_PATCHES) {
    if (!p.file.test(name) || !p.from.test(src)) continue;
    src = src.replace(p.from, p.to);
  }
  return src;
}

function toEs5(src, name) {
  src = patchCharTables(src.replace(/\r\n/g, '\n'), name);
  const r = babel.transformSync(src, {
    filename: name, babelrc: false, configFile: false, sourceType: 'script', compact: true, comments: false,
    generatorOpts: { jsescOption: { minimal: true } }, // literals stay UTF-8, not \u escapes
    plugins: [safirPasses],
    presets: [[require.resolve('@babel/preset-env'), {
      targets: { ie: '11' }, loose: true, modules: false,
      exclude: ['transform-for-of', 'transform-typeof-symbol', 'transform-regenerator', 'transform-async-to-generator'],
    }]],
    assumptions: { iterableIsArray: true, arrayLikeIsIterable: true, noDocumentAll: true },
  });
  return r.code;
}

// Scripts that do not fit the 160 KB script arena (SAFIR_JS_ARENA_BYTES) even after the passes
// above, with the arena they load in (KB, measured with tests/test_hook_js SAFIR_JS_ARENA_KB).
// The console says so instead of a parse error; the host test loads them at this size.
const BIG_ARENA = {
  'NS_0100A9501759E000_MAGES_Famicom_Tantei_Club_Emio.js': 384, // 128 KB charset string in the source
};

// True when a script hooks a version only by Ryujinx's code hashes (H0123456789abcdef: handler):
// the console has no use for those.
function hashOnly(source, ver) {
  const src = source.replace(/\/\/[^\n]*/g, '');
  const at = new RegExp('[\'"]' + ver.replace(/\./g, '\\.') + '[\'"]\\s*:\\s*\\{').exec(src);
  if (!at) return false;
  let depth = 1;
  let i = at.index + at[0].length;
  const from = i;
  for (; i < src.length && depth; i++) depth += src[i] === '{' ? 1 : src[i] === '}' ? -1 : 0;
  const block = src.slice(from, i);
  return /\bH[0-9a-f]{16}\b/i.test(block) && !/0x[0-9a-f]+/i.test(block.replace(/bind_\([^)]*\)/g, ''));
}

function safeName(f) { return f.replace(/[^A-Za-z0-9._-]/g, '_'); } // same rule as require() in prelude.js

// One script per title: a Japanese variant first, never an English/Chinese one.
function rank(file) {
  if (/_JP\.js$/i.test(file)) return 0;
  if (/_(EN|CN|English|Chinese|USA|TW)\.js$/i.test(file)) return 2;
  return 1;
}

function main() {
  const argv = process.argv.slice(2);
  const li = argv.indexOf('--luna');
  const luna = li >= 0 ? argv.splice(li, 3).slice(1) : null;
  const [srcDir, outArg, commit = 'unknown'] = argv;
  if (!srcDir || (luna && luna.length !== 2)) {
    console.error('usage: build_hook_scripts.js SCRIPTS_DIR [OUT_DIR] [COMMIT] [--luna LUNA_DIR LUNA_COMMIT]');
    process.exit(2);
  }
  const outDir = outArg || path.join(__dirname, '..', '..', 'assets', 'hooks');
  fs.mkdirSync(outDir, { recursive: true });
  for (const f of fs.readdirSync(outDir)) if (f.endsWith('.js') || f === 'index.txt') fs.unlinkSync(path.join(outDir, f));

  const files = fs.readdirSync(srcDir).filter((f) => /^NS_[0-9A-Fa-f]{16}_.*\.js$/.test(f)).sort();
  const byTitle = new Map();
  let failed = 0;
  for (const f of files.concat(LIBS)) {
    let code;
    try {
      code = toEs5(fs.readFileSync(path.join(srcDir, f), 'utf8'), f);
    } catch (e) {
      console.error('skip ' + f + ': ' + String(e.message).split('\n')[0]);
      failed++;
      continue;
    }
    // ASCII-only names: the SD card, FTP servers and fopen on the console all take them.
    fs.writeFileSync(path.join(outDir, safeName(f)), code);
    const m = /^NS_([0-9A-Fa-f]{16})_/.exec(f);
    if (!m) continue;
    const tid = m[1].toUpperCase();
    if (!byTitle.has(tid) || rank(f) < rank(byTitle.get(tid))) byTitle.set(tid, safeName(f));
  }
  let lunaNote = '';
  const more = new Map(); // title -> [' <script> ver=<version>'] for versions its script does not have
  if (luna) {
    const { generate } = require('./lunahook_import.js');
    const read = (f) => fs.readFileSync(f, 'utf8').replace(/^\uFEFF/, '');
    const raw = new Map(files.map((f) => [safeName(f), f]));
    const own = (tid) => {
      if (!byTitle.has(tid)) return null;
      const code = read(path.join(outDir, byTitle.get(tid)));
      const source = read(path.join(srcDir, raw.get(byTitle.get(tid))));
      const table = [...new Set([...code.matchAll(/['"](\d+\.\d+(?:\.\d+)?)['"]/g)].map((x) => x[1]))];
      return { versions: table.filter((v) => !hashOnly(source, v)), table: table.length > 0, source };
    };
    const template = (prefix) => read(path.join(srcDir, files.find((f) => f.startsWith(prefix))));
    const charsets = (n) => read(path.join(luna[0], CHARSETS, 'charset_' + n + '.txt')).replace(/[\r\n]/g, '');
    const cpp = read(path.join(luna[0], 'src/NativeImpl/LunaHook/LunaHook/emulators/yuzu_1.cpp'));
    const r = generate(cpp.replace(/\r\n/g, '\n'), luna[1], own, template, charsets);
    let extra = 0;
    for (const sc of r.scripts) {
      fs.writeFileSync(path.join(outDir, sc.file), toEs5(sc.code, sc.file));
      if (sc.versions) { more.set(sc.tid, sc.versions.map((v) => ' ' + sc.file + ' ver=' + v)); extra++; }
      else byTitle.set(sc.tid, sc.file);
    }
    const st = r.stats;
    console.log('lunahook: ' + st.entries + ' entries, ' + st.taken + ' simple, ' + st.ported + ' by hand (' + st.badFilter + ' filters and ' +
                st.custom + ' custom readers left out), ' + (r.scripts.length - extra) + ' new titles, ' + extra + ' titles with more versions');
    lunaNote = '# + LunaHook (NS_*_LH_*.js): https://github.com/HIllya51/LunaTranslator @ ' + luna[1] + ' (GPL-3.0).';
  }
  fs.copyFileSync(path.join(__dirname, 'prelude.js'), path.join(outDir, '_prelude.js'));
  const lines = [
    '# Safir text hooks: title ID -> script. Built by tools/js/build_hook_scripts.js from',
    '# https://github.com/0xDC00/scripts @ ' + commit + ' (MIT License, see LICENSE-0xDC00.txt).',
  ];
  if (lunaNote) lines.push(lunaNote);
  for (const [tid, f] of [...byTitle.entries()].sort()) { // the plain line first: Safir 0.4 and older read only that one
    lines.push(tid + ' ' + f + (BIG_ARENA[f] ? ' arena=' + BIG_ARENA[f] : ''));
    for (const x of more.get(tid) || []) lines.push(tid + x);
  }
  fs.writeFileSync(path.join(outDir, 'index.txt'), lines.join('\n') + '\n');
  console.log('scripts: ' + files.length + ', titles: ' + byTitle.size + ', failed: ' + failed + ' -> ' + outDir);
}

module.exports = { patchCharTables };
if (require.main === module) main();
