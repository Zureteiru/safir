#!/usr/bin/env node
// Safir hook fixes: sign and publish fixes, read debug reports. Node only (no packages).
//
//   node tools/fixes/safir_fixes.js keygen            make the signing key (once, on the owner's PC)
//   node tools/fixes/safir_fixes.js build <title id>   fixes/<title id>/ -> dist/fixes/<title id>.fix (signed)
//   node tools/fixes/safir_fixes.js publish <title id> build, then upload to the fix server (KV)
//   node tools/fixes/safir_fixes.js reports [title id] list the debug reports consoles sent
//
// A fix folder fixes/<title id>/ holds any of:
//   relocs.txt    lines "<game ver> <script ver> <old emu hex> <new emu hex>" (hooks/relocs.txt without the title)
//   index.txt     the title's script name, when 0xDC00's index has none
//   *.js          hook scripts (read on the console before hooks/)
//
// The private key lives in %USERPROFILE%\.safir\fix_signing_key.pem (never in the repo); keygen
// writes the public key into include/safir_fix_pubkey.h, which the Switch build compiles in.
// Wrangler: $WRANGLER, else server/node_modules/.bin/wrangler, else "npx wrangler".
'use strict';
const crypto = require('crypto');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { execFileSync } = require('child_process');

const ROOT = path.join(__dirname, '..', '..');
const KEY = process.env.SAFIR_FIX_KEY || path.join(os.homedir(), '.safir', 'fix_signing_key.pem'); // env: tests
const PUBH = path.join(ROOT, 'include', 'safir_fix_pubkey.h');
const OUT = path.join(ROOT, 'dist', 'fixes');
const SERVER = path.join(ROOT, 'server');

function die(msg) { console.error(msg); process.exit(1); }
function tidArg(a) {
  if (!a || !/^[0-9A-Fa-f]{16}$/.test(a)) die('a 16-digit title id is needed');
  return a.toUpperCase();
}

function writePubHeader(raw) {
  const bytes = [...raw].map(b => '0x' + b.toString(16).padStart(2, '0'));
  const rows = [];
  for (let i = 0; i < 32; i += 8) rows.push('    ' + bytes.slice(i, i + 8).join(', ') + ',');
  fs.writeFileSync(PUBH, [
    '/* include/safir_fix_pubkey.h: the fix server\'s public key (Ed25519). Written by',
    ' * tools/fixes/safir_fixes.js keygen; all zeros = no key, so Safir downloads no fixes. */',
    '#ifndef SAFIR_FIX_PUBKEY_H',
    '#define SAFIR_FIX_PUBKEY_H',
    'static const unsigned char kSafirFixPubKey[32] = {',
    ...rows,
    '};',
    '#endif',
    '',
  ].join('\n'));
}

function keygen() {
  if (fs.existsSync(KEY)) die(`${KEY} exists already. Keep it: a new key needs a new Safir build on every console.`);
  const k = crypto.generateKeyPairSync('ed25519');
  fs.mkdirSync(path.dirname(KEY), { recursive: true });
  fs.writeFileSync(KEY, k.privateKey.export({ format: 'pem', type: 'pkcs8' }), { mode: 0o600 });
  writePubHeader(k.publicKey.export({ format: 'der', type: 'spki' }).subarray(12));
  console.log(`private key: ${KEY} (back it up; never commit or share it)`);
  console.log(`public key:  ${PUBH} (rebuild Safir: build_switch.ps1)`);
}

function build(tid) {
  const dir = path.join(ROOT, 'fixes', tid);
  if (!fs.existsSync(dir)) die(`no folder ${dir}`);
  if (!fs.existsSync(KEY)) die(`no signing key (${KEY}): run "keygen" first`);
  const lines = ['safir-fix 1', `title ${tid}`];
  const idx = path.join(dir, 'index.txt');
  if (fs.existsSync(idx)) lines.push(`index ${fs.readFileSync(idx, 'utf8').trim()}`);
  const rel = path.join(dir, 'relocs.txt');
  if (fs.existsSync(rel))
    for (const l of fs.readFileSync(rel, 'utf8').split(/\r?\n/)) {
      const t = l.trim();
      if (!t || t.startsWith('#')) continue;
      if (t.split(/\s+/).length !== 4) die(`relocs.txt: "${t}" needs 4 fields`);
      lines.push(`reloc ${tid} ${t}`);
    }
  let body = Buffer.from(lines.join('\n') + '\n');
  for (const f of fs.readdirSync(dir).sort()) {
    if (!f.endsWith('.js')) continue;
    if (!/^[A-Za-z0-9._-]+$/.test(f)) die(`script name ${f}: letters, digits, . _ - only`);
    const data = fs.readFileSync(path.join(dir, f));
    body = Buffer.concat([body, Buffer.from(`script ${f} ${data.length}\n`), data, Buffer.from('\n')]);
  }
  const key = crypto.createPrivateKey(fs.readFileSync(KEY));
  const sig = crypto.sign(null, body, key);
  const file = Buffer.concat([Buffer.from('safir-sig ' + sig.toString('hex') + '\n'), body]);
  fs.mkdirSync(OUT, { recursive: true });
  const out = path.join(OUT, tid + '.fix');
  fs.writeFileSync(out, file);
  console.log(`${out}: ${file.length} bytes`);
  return out;
}

function wrangler(args) {
  const local = path.join(SERVER, 'node_modules', '.bin', process.platform === 'win32' ? 'wrangler.cmd' : 'wrangler');
  const w = process.env.WRANGLER || (fs.existsSync(local) ? local : null);
  const opts = { cwd: SERVER, encoding: 'utf8', stdio: ['ignore', 'pipe', 'inherit'], shell: process.platform === 'win32' };
  return w ? execFileSync(w, args, opts) : execFileSync('npx', ['wrangler', ...args], opts);
}

function publish(tid) {
  const file = build(tid);
  wrangler(['kv', 'key', 'put', '--binding', 'FIXES', '--remote', `fix:${tid}`, '--path', file]);
  console.log(`published fix:${tid}`);
}

function reports(tid) {
  const prefix = 'report:' + (tid || '');
  const keys = JSON.parse(wrangler(['kv', 'key', 'list', '--binding', 'FIXES', '--remote', '--prefix', prefix]));
  if (keys.length === 0) { console.log('no reports'); return; }
  for (const k of keys) {
    console.log(`==== ${k.name}`);
    console.log(wrangler(['kv', 'key', 'get', '--binding', 'FIXES', '--remote', k.name, '--text']).trimEnd());
  }
}

const [cmd, arg] = process.argv.slice(2);
if (cmd === 'keygen') keygen();
else if (cmd === 'build') build(tidArg(arg));
else if (cmd === 'publish') publish(tidArg(arg));
else if (cmd === 'reports') reports(arg ? tidArg(arg) : '');
else die('usage: safir_fixes.js keygen | build <title id> | publish <title id> | reports [title id]');
