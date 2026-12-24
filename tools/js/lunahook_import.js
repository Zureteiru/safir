// LunaHook's Switch hook table (LunaTranslator, GPL-3.0, like Safir) -> Safir hook scripts, for
// the titles 0xDC00/scripts has no script for. Used by build_hook_scripts.js --luna.
//
// Source: src/NativeImpl/LunaHook/LunaHook/emulators/yuzu_1.cpp, the emfunctionhooks_1[] table:
//   {emu addr, {type, register, padding, text_fun, filter_fun, title id(s), version}}
// An entry is taken when it reads one string from a register (+ padding) in a 64-bit game
// (addr >= 0x80004000), with no custom text_fun, and its filter is 0 or translates to JS:
// the filter's body may only copy the buffer, edit it with re::sub, strReplace and LunaHook's
// Char/String filters and replacers, call other filters of that form, and drop repeats. Anything
// else (state, branches, Shift-JIS byte patterns) needs a hand translation in lunahook_ports.js,
// or the whole entry is left out.
//
// A title without a 0xDC00 script gets hand-translated entries only for versions that have no entry
// of the simple kind.
// A title with a 0xDC00 script gets a second script for the versions that script does not have:
// index.txt names it on a second line, `<title> <script> ver=<version>`.
'use strict';
const ports = require('./lunahook_ports.js');

// C++ string literal (R"(..)", L"..", u8"..", "..") at src[i] -> { value, end } or null.
function cppString(src, i) {
  const m = /^(u8|L|u|U)?(R?)"/.exec(src.slice(i));
  if (!m) return null;
  let j = i + m[0].length;
  if (m[2]) { // raw: R"delim( ... )delim"
    const open = src.indexOf('(', j);
    const delim = src.slice(j, open);
    const close = src.indexOf(')' + delim + '"', open);
    if (close < 0) return null;
    return { value: src.slice(open + 1, close), end: close + delim.length + 2 };
  }
  let v = '';
  for (; j < src.length && src[j] !== '"'; j++) {
    if (src[j] !== '\\') { v += src[j]; continue; }
    const c = src[++j];
    if (c === 'n') v += '\n';
    else if (c === 'r') v += '\r';
    else if (c === 't') v += '\t';
    else if (c === '0') v += '\0';
    else if (c === 'x') {
      const h = /^[0-9A-Fa-f]+/.exec(src.slice(j + 1))[0];
      const code = parseInt(h, 16);
      if (code >= 0x80) return null; // a Shift-JIS byte pattern: no JS equivalent on decoded text
      v += String.fromCharCode(code);
      j += h.length;
    } else if (c === 'u') { v += String.fromCharCode(parseInt(src.substr(j + 1, 4), 16)); j += 4; }
    else v += c; // \\ \" \' \?
  }
  return { value: v, end: j + 1 };
}

// Arguments of a call: string and char literals (TEXTANDLEN(x) is x), and identifiers.
function args(text) {
  const out = [];
  let i = 0;
  while (i < text.length) {
    while (/[\s,]/.test(text[i] || '')) i++;
    if (i >= text.length) break;
    let k;
    if ((k = /^TEXTANDLEN\(/.exec(text.slice(i)))) { // TEXTANDLEN("x") -> "x"
      const str = cppString(text, i + k[0].length);
      if (!str || text[str.end] !== ')') return null;
      out.push({ str: str.value });
      i = str.end + 1;
      continue;
    }
    if ((k = /^(?:u8|L|u|U)?'(\\.|[^'\\])'/.exec(text.slice(i)))) {
      const c = cppString('"' + k[1] + '"', 0);
      if (!c) return null;
      out.push({ str: c.value });
      i += k[0].length;
      continue;
    }
    if ((k = /^[A-Za-z_][A-Za-z0-9_]*/.exec(text.slice(i))) && !/^(u8|L|u|U|R|LR|u8R)["']/.test(text.slice(i))) {
      out.push({ id: k[0] });
      i += k[0].length;
      continue;
    }
    const str = cppString(text, i);
    if (!str) return null;
    out.push({ str: str.value });
    i = str.end;
  }
  return out;
}

// Splits a function body into statements (top level ';', strings respected).
function statements(body) {
  const out = [];
  let cur = '';
  for (let i = 0; i < body.length; i++) {
    const str = /^(u8|L|u|U)?R?"/.test(body.slice(i)) && (i === 0 || !/[A-Za-z0-9_]/.test(body[i - 1])) ? cppString(body, i) : null;
    if (str) { cur += body.slice(i, str.end); i = str.end - 1; continue; }
    const ch = /^(?:u8|L|u|U)?'(\\.|[^'\\])'/.exec(body.slice(i));
    if (ch && (i === 0 || !/[A-Za-z0-9_]/.test(body[i - 1]) || /(u8|L|u|U)$/.test(body.slice(0, i)))) { cur += ch[0]; i += ch[0].length - 1; continue; }
    if (body[i] === ';') { out.push(cur.trim().replace(/\s+/g, ' ')); cur = ''; continue; }
    if (body[i] === '{' || body[i] === '}') return null; // blocks: not a plain chain
    cur += body[i];
  }
  if (cur.trim()) return null;
  return out.filter((x) => x);
}

function jsStr(v) { return JSON.stringify(v); }

// LunaHook's own filters (util/stringfilters.cpp), by name.
const BUILTIN = {
  NewLineCharFilterA: "s = s.split('\\n').join('');",
  NewLineCharFilterW: "s = s.split('\\n').join('');",
  NewLineCharToSpaceA: "s = s.split('\\n').join(' ');",
  NewLineCharToSpaceW: "s = s.split('\\n').join(' ');",
};

// Filter name -> JS function body (string) or null when it does not translate.
// The JS keeps one value, s = the text buffer. The C++ copy `auto v = buffer->strW()` is that
// value while it is fresh; edits to v reach the buffer only at buffer->from(v), and a buffer
// edit makes v stale. Anything that would let the two differ is refused.
function makeFilters(src) {
  const bodies = new Map();
  const re = /\n    void ([A-Za-z0-9_]+)\(TextBuffer \*buffer, HookParam \*[A-Za-z0-9_]*\)\s*\n    \{\n([\s\S]*?)\n    \}(?=\n)/g;
  let m;
  while ((m = re.exec(src))) bodies.set(m[1], m[2].replace(/\/\/[^\n]*/g, ''));
  const done = new Map();
  function tr(name, depth) {
    if (BUILTIN[name]) return BUILTIN[name] + ' return s;';
    if (done.has(name)) return done.get(name);
    done.set(name, null);
    const body = bodies.get(name);
    if (!body || depth > 4) return null;
    const st = statements(body);
    if (!st) return null;
    const js = [];
    let v = null;        // the C++ copy's name while it is fresh
    let dirty = false;   // v edited since the last buffer->from(v)
    let lastVar = null;  // `static std::wstring last;` dedupe (the script dedupes anyway)
    const lit = (a, n) => a && a.length === n && a.every((x) => x.str !== undefined);
    for (const x of st) {
      let k;
      if ((k = /^(?:auto|std::w?string|std::u32string) ([A-Za-z_]\w*) = (?:buffer->str(?:A|W|AW)\(\)|utf32_to_utf16\(buffer->viewU\(\)\))$/.exec(x))) {
        if (dirty) return null;
        v = k[1];
        continue;
      }
      if ((k = /^static std::w?string ([A-Za-z_]\w*)$/.exec(x))) { lastVar = k[1]; continue; }
      if (lastVar && v && (x === 'if (' + lastVar + ' == ' + v + ') return buffer->clear()' || x === lastVar + ' = ' + v)) continue;
      if ((k = /^([A-Za-z_]\w*) = re::sub\(\1, ([\s\S]*)\)$/.exec(x))) {
        if (k[1] !== v) return null;
        const a = args(k[2]);
        if (!a || !(lit(a, 1) || lit(a, 2))) return null;
        try { new RegExp(a[0].str, 'g'); } catch (e) { return null; }
        js.push('s = s.replace(new RegExp(' + jsStr(a[0].str) + ", 'g'), " + jsStr(a[1] ? a[1].str : '') + ');');
        dirty = true;
        continue;
      }
      if ((k = /^([A-Za-z_]\w*) = filterBlankLinesFromString\(\1\)$/.exec(x))) {
        if (k[1] !== v) return null;
        js.push("s = s.replace(/(?:\\r\\n|\\n|^)\\s*(?=\\r\\n|\\n|$)/g, '');");
        dirty = true;
        continue;
      }
      if ((k = /^(?:([A-Za-z_]\w*) = )?strReplace\(([A-Za-z_]\w*), ([\s\S]*)\)$/.exec(x))) {
        if (k[2] !== v || (k[1] && k[1] !== v)) return null;
        const a = args(k[3]);
        if (!a || !(lit(a, 1) || lit(a, 2))) return null;
        js.push('s = s.split(' + jsStr(a[0].str) + ').join(' + jsStr(a[1] ? a[1].str : '') + ');');
        dirty = true;
        continue;
      }
      if ((k = /^buffer->from\((?:utf16_to_utf32\()?([A-Za-z_]\w*)\)?\)$/.exec(x))) {
        if (k[1] !== v) return null;
        dirty = false;
        continue;
      }
      // Edits of the buffer itself: only while the copy has no unsaved edits; the copy is stale after.
      const bufOp = /^(CharFilter|CharReplacer|StringFilter|StringReplacer|StringCharReplacer)\(buffer, ([\s\S]*)\)$/.exec(x);
      if (bufOp) {
        if (dirty) return null;
        const a = args(bufOp[2]);
        const op = bufOp[1];
        if ((op === 'CharFilter' || op === 'StringFilter') && lit(a, 1)) js.push('s = s.split(' + jsStr(a[0].str) + ").join('');");
        else if ((op === 'CharReplacer' || op === 'StringReplacer' || op === 'StringCharReplacer') && lit(a, 2))
          js.push('s = s.split(' + jsStr(a[0].str) + ').join(' + jsStr(a[1].str) + ');');
        else return null;
        v = null;
        continue;
      }
      if ((k = /^([A-Za-z0-9_]+)\(buffer, hp\)$/.exec(x))) {
        if (dirty) return null;
        const inner = tr(k[1], depth + 1);
        if (inner === null) return null;
        js.push('s = (function (s) {' + inner + '})(s);');
        v = null;
        continue;
      }
      return null;
    }
    if (dirty) return null;
    const out = js.join(' ') + ' return s;';
    done.set(name, out);
    return out;
  }
  return (name) => tr(name, 0);
}

function parseTable(src) {
  const start = src.indexOf('emfunctionhooks_1[] = {');
  if (start < 0) throw new Error('lunahook: emfunctionhooks_1 not found');
  const body = src.slice(start, src.indexOf('\n};', start));
  // version: "1.0.0", or nullptr for every version. A trailing // comment may follow.
  const ent = /^\{(0x[0-9A-Fa-f]+),\s*\{([^,]+),\s*([^,]+),\s*([^,]+),\s*([^,]+),\s*([^,]+),\s*(.+?),\s*(?:"([^"]*)"|nullptr)\}\},?\s*(?:\/\/\s*(.*))?$/;
  const rows = [];
  let name = '';
  for (const line of body.split('\n')) {
    const s = line.trim();
    if (s.startsWith('//')) { name = s.slice(2).trim(); continue; }
    const m = ent.exec(s);
    if (!m) continue;
    rows.push({
      addr: parseInt(m[1], 16), type: m[2].trim(), reg: parseInt(m[3]), pad: parseInt(m[4]), textFun: m[5].trim(),
      filter: m[6].trim(), tids: (m[7].match(/0x([0-9A-Fa-f]{16})ull/g) || []).map((t) => t.slice(2, 18).toUpperCase())
        .map((t) => t.replace(/800$/, '000')), // ...800 is the ID of a game's update: it runs with the game's own ID
      ver: m[8] === undefined ? null : m[8], name, note: (m[9] || '').trim(),
    });
  }
  return rows;
}

function reader(type) {
  if (/CODEC_UTF16/.test(type)) return 'readUtf16String';
  if (/CODEC_UTF8/.test(type)) return 'readUtf8String';
  if (/CODEC_UTF32/.test(type)) return 'readUtf32String';
  return 'readShiftJisString'; // no codec: code page 932
}

// Source of a filter as a JS function, null when there is none.
function filterFn(name, translated) {
  const f = ports.FILTERS[name];
  if (!f) { const body = translated(name); return body === null ? null : 'function (s) {' + body + '}'; }
  return (row) => f(row).replace(/@(\w+)@(?=\))/g, (all, n) => {
    const inner = filterFn(n, translated);
    if (inner === null) throw new Error('lunahook port ' + name + ': no filter ' + n);
    return typeof inner === 'string' ? inner : inner(row);
  });
}

// MAGES engine: the 0xDC00 script with the same character table, with this title's addresses.
function magesScript(rows, template, charset, filter) {
  const byVer = new Map();
  for (const r of rows) {
    if (!byVer.has(r.ver)) byVer.set(r.ver, []);
    byVer.get(r.ver).push('[' + (r.addr - 0x80004000) + ']: mainHandler.bind_(null, "text")');
  }
  const table = [...byVer].map(([v, h]) => jsStr(v) + ': { ' + h.join(', ') + ' }').join(', ');
  const put = (src, re, to) => {
    if (!re.test(src)) throw new Error('lunahook: MAGES template without ' + re);
    return src.replace(re, () => to);
  };
  let src = put(template.replace(/\r\n/g, '\n'), /setHook\(\{\n[\s\S]*?\}\[globalThis\.gameVer = globalThis\.gameVer \?\? gameVer\]\);/,
    'setHook({ ' + table + ' }[globalThis.gameVer = globalThis.gameVer ?? gameVer]);' +
    (filter ? '\ntrans.replace(' + filter + ');' : ''));
  src = put(src, /const gameVer = (["'])[^"']*\1;/, 'const gameVer = ' + jsStr(rows[0].ver) + ';');
  if (charset) src = put(src, /function createTable\(\) \{[\s\S]*$/, 'function createTable() { return ' + jsStr(charset) + '; }\n');
  return src;
}

// -> { scripts: [{ tid, file, code, versions }], stats }.
// own(tid): the title's 0xDC00 script as { versions, table, source }, or null. versions: those its
// version table has addresses for; table: it has a version table at all. An entry in scripts with versions is a second script, for those versions only.
// template(prefix): source of the 0xDC00 script with that name. charset(n): LunaHook's MAGES table.
function generate(src, commit, own, template, charset) {
  const filterJs = makeFilters(src);
  const byTitle = new Map();
  const stats = { entries: 0, taken: 0, ported: 0, badFilter: 0, custom: 0 };
  for (const r of parseTable(src)) {
    stats.entries++;
    // "One character, refreshed like mad": no readable text, and each call stops the game.
    if (/疯狂刷新/.test(r.note)) { stats.custom++; continue; }
    if (r.addr < 0x80004000 || /USING_CHAR/.test(r.type) || isNaN(r.reg) || isNaN(r.pad)) { stats.custom++; continue; }
    const row = Object.assign({ f: null, port: false }, r);
    if (r.textFun === 'mages_readstring') {
      if (!(r.pad in ports.MAGES) || !r.ver) { stats.custom++; continue; }
      row.mages = true;
    } else if (r.textFun !== '0') {
      if (!ports.READERS[r.textFun]) { stats.custom++; continue; }
      row.port = true;
    }
    if (r.filter !== '0') {
      const f = filterFn(r.filter, filterJs);
      if (f === null) { stats.badFilter++; continue; }
      if (typeof f === 'string') row.f = f;
      else { row.f = f(r); row.port = true; }
    }
    if (row.port || row.mages) stats.ported++; else stats.taken++;
    for (const tid of r.tids) {
      if (!byTitle.has(tid)) byTitle.set(tid, { name: r.name, rows: [] });
      byTitle.get(tid).rows.push(row);
    }
  }
  const scripts = [];
  for (const [tid, t] of [...byTitle.entries()].sort()) {
    const mine = own(tid);
    let rows = t.rows;
    if (mine) {
      if (!mine.table) continue; // hooks every version, or finds the text in another way
      rows = rows.filter((r) => r.ver !== null && mine.versions.indexOf(r.ver) < 0);
    }
    const simple = rows.filter((r) => !r.port && !r.mages).map((r) => r.ver);
    if (!mine) rows = rows.filter((r) => (!r.port && !r.mages) || (simple.indexOf(r.ver) < 0 && simple.indexOf(null) < 0));
    // only the speaker's name: Safir would show that in place of the scanned text
    else rows = rows.filter((r) => rows.some((x) => x.ver === r.ver && x.note !== 'name'));
    if (!rows.length) continue;
    const safe = t.name.replace(/[^A-Za-z0-9]+/g, '_').replace(/^_|_$/g, '').slice(0, 60) || 'game';
    const extra = mine ? [...new Set(rows.map((r) => r.ver))] : null;
    if (rows.some((r) => r.mages)) {
      const pad = rows[0].pad;
      if (rows.some((r) => !r.mages || r.pad !== pad || r.f !== rows[0].f)) throw new Error('lunahook: mixed MAGES entries for ' + tid);
      const code = magesScript(rows, mine ? mine.source : template(ports.MAGES[pad]), !mine && pad === 9 ? charset(9) : null, rows[0].f);
      scripts.push({ tid, file: 'NS_' + tid + '_LH_MAGES_' + safe + '.js', code, versions: extra });
      continue;
    }
    const filters = [];
    const readers = [];
    const versions = new Map();
    const index = (list, x) => { let i = list.indexOf(x); if (i < 0) i = list.push(x) - 1; return i; };
    for (const r of rows) {
      const fi = r.f === null ? -1 : index(filters, r.f);
      if (!versions.has(r.ver)) versions.set(r.ver, []);
      let call;
      if (r.port) {
        const rd = r.textFun !== '0' ? ports.READERS[r.textFun](r)
          : 'function (regs) { return regs[' + r.reg + '].value.add(' + r.pad + ').' + reader(r.type) + '(); }';
        call = 'port.bind_(null, ' + index(readers, rd) + ', ' + fi + ');';
      } else call = 'send.bind_(null, ' + r.reg + ', ' + r.pad + ', ' + jsStr(reader(r.type)) + ', ' + fi + ');';
      versions.get(r.ver).push('h[' + jsStr((r.addr - 0x80004000).toString()) + '] = ' + call);
    }
    const firstVer = [...versions.keys()].find((v) => v !== null) || '1.0.0';
    const lines = [
      '// ' + tid + ' ' + t.name.replace(/[\r\n]/g, ' '),
      '// Generated by tools/js/lunahook_import.js from LunaHook\'s yuzu_1.cpp (LunaTranslator @ ' + commit + ', GPL-3.0).',
      'var gameVer = ' + jsStr(firstVer) + ';',
      "var setHook = require('./libYuzu.js').setHook;",
    ];
    if (readers.length) lines.push('var st = {};');
    lines.push('var filters = [' + filters.join(', ') + '];', 'var last = null;');
    if (rows.some((r) => !r.port)) {
      lines.push(
        'var send = trans.send(function (regs, reg, pad, read, fi) {',
        '  var s = regs[reg].value.add(pad)[read]();',
        '  if (!s) return null;',
        '  if (fi >= 0) s = filters[fi](s);',
        '  if (s === last) return null;',
        '  last = s;',
        '  return s;',
        '});');
    }
    if (readers.length) {
      lines.push(
        'var readers = [' + readers.join(', ') + '];',
        'var port = trans.send(function (regs, ri, fi) {',
        '  var s = readers[ri](regs);',
        '  if (s && fi >= 0) s = filters[fi](s);',
        '  if (!s || s === last) return null;',
        '  last = s;',
        '  return s;',
        '});');
    }
    lines.push('var byVer = {};');
    for (const [ver, hooks] of versions) {
      if (ver === null) continue;
      lines.push('byVer[' + jsStr(ver) + '] = (function () { var h = {}; ' + hooks.join(' ') + ' return h; })();');
    }
    lines.push('globalThis.gameVer = globalThis.gameVer != null ? globalThis.gameVer : gameVer;');
    if (versions.has(null)) { // LunaHook's nullptr: these addresses hold in every version
      lines.push('(function (h) { ' + versions.get(null).join(' ') + ' setHook(h); })({});');
    }
    lines.push('if (byVer[globalThis.gameVer]) setHook(byVer[globalThis.gameVer]);');
    scripts.push({ tid, file: 'NS_' + tid + '_LH_' + safe + '.js', code: lines.join('\n') + '\n', versions: extra });
  }
  return { scripts, stats };
}

module.exports = { generate, parseTable, makeFilters, cppString };
