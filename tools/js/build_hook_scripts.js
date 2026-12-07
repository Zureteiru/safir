#!/usr/bin/env node
// Builds assets/hooks/ from 0xDC00/scripts (MIT): every Switch script (NS_*.js) and the helper
// libraries they require, converted to ES5 for MicroQuickJS, plus _prelude.js and index.txt.
//
//   cd tools/js && npm ci
//   node build_hook_scripts.js <scripts checkout> [out dir, default ../../assets/hooks] [commit]
//
// Get the scripts with: git clone https://github.com/0xDC00/scripts && git -C scripts checkout <commit>
// The commit Safir ships is in assets/hooks/index.txt.
'use strict';
const fs = require('fs');
const path = require('path');
const babel = require('@babel/core');

const [srcDir, outArg, commit = 'unknown'] = process.argv.slice(2);
if (!srcDir) { console.error('usage: build_hook_scripts.js SCRIPTS_DIR [OUT_DIR] [COMMIT]'); process.exit(2); }
const outDir = outArg || path.join(__dirname, '..', '..', 'assets', 'hooks');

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

function toEs5(src, name) {
  const r = babel.transformSync(src, {
    filename: name, babelrc: false, configFile: false, sourceType: 'script', compact: true, comments: false,
    plugins: [safirPasses],
    presets: [[require.resolve('@babel/preset-env'), {
      targets: { ie: '11' }, loose: true, modules: false,
      exclude: ['transform-for-of', 'transform-typeof-symbol', 'transform-regenerator', 'transform-async-to-generator'],
    }]],
    assumptions: { iterableIsArray: true, arrayLikeIsIterable: true, noDocumentAll: true },
  });
  return r.code;
}

function safeName(f) { return f.replace(/[^A-Za-z0-9._-]/g, '_'); } // same rule as require() in prelude.js

// One script per title: a Japanese variant first, never an English/Chinese one.
function rank(file) {
  if (/_JP\.js$/i.test(file)) return 0;
  if (/_(EN|CN|English|Chinese|USA|TW)\.js$/i.test(file)) return 2;
  return 1;
}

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
fs.copyFileSync(path.join(__dirname, 'prelude.js'), path.join(outDir, '_prelude.js'));
const lines = [
  '# Safir text hooks: title ID -> script. Built by tools/js/build_hook_scripts.js from',
  '# https://github.com/0xDC00/scripts @ ' + commit + ' (MIT License, see LICENSE-0xDC00.txt).',
];
for (const [tid, f] of [...byTitle.entries()].sort()) lines.push(tid + ' ' + f);
fs.writeFileSync(path.join(outDir, 'index.txt'), lines.join('\n') + '\n');
console.log('scripts: ' + files.length + ', titles: ' + byTitle.size + ', failed: ' + failed + ' -> ' + outDir);
