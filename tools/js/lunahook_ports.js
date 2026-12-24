// Hand translations of LunaHook code that lunahook_import.js cannot translate by itself
// (src/NativeImpl/LunaHook/LunaHook/emulators/yuzu_1.cpp in LunaTranslator, GPL-3.0, like Safir).
//
// FILTERS[name](row) -> source of a JS function (s) that returns the text, '' for "not this one".
// READERS[name](row) -> source of a JS function (regs) that returns the text.
// `@name@` inside a source is another filter as a function. `st` is one object per script, for
// filters that work together. ES5 only (MicroQuickJS).
//
// One difference on purpose: LunaHook sends only the new end of a text that grows (substr of the
// last text). Safir shows the text box, so these ports send the whole text.
'use strict';

// Remembers the last n texts: true when s is one of them.
const LRU = (n) => 'var seen = []; function touch(s) { var i = seen.indexOf(s); if (i >= 0) seen.splice(i, 1); ' +
  'seen.unshift(s); if (seen.length > ' + n + ') seen.pop(); return i >= 0; }';
const ends = '(last.length >= s.length && last.substring(last.length - s.length) === s)';
const closure = (vars, body) => '(function () { ' + vars + ' return function (s) { ' + body + ' }; })()';

const HALF = '｢｣ｧｨｩｪｫｬｭｮｱｲｳｴｵｶｷｸｹｺｻｼｽｾｿﾀﾁﾂﾃﾄﾅﾆﾇﾈﾉﾊﾋﾌﾍﾎﾏﾐﾑﾒﾓﾔﾕﾖﾗﾘﾙﾚﾛﾜｦﾝｰｯ､?｡!○･ﾟﾞ';
const FULL = '「」ぁぃぅぇぉゃゅょあいうえおかきくけこさしすせそたちつてとなにぬねのはひふへほまみむめもやゆよらりるれろわをんーっ、？。！〇…？！';
const KANA = 's = s.replace(/[｢-ﾟ]/g, function (c) { var i = ' + JSON.stringify(HALF) + '.indexOf(c); return i < 0 ? c : ' +
  JSON.stringify(FULL) + '.charAt(i); });';
const DASHES = "s = s.replace(/[㊤㊥㊦]/g, '―').replace(/㌻/g, '');";
const DEDUPE = () => closure("var last = '';", "if (s === last) return ''; last = s; return s;");

const BDD = "function (s) { return s.replace(/#Ruby\\[(.*?),(.*?)\\]/g, '$1').replace(/#Color\\[\\d+\\]/g, '')" +
  ".replace(/　*#n　*/g, '').replace(/#[A-Za-z]+\\[[\\d\\-,\\.]*\\]/g, ''); }";

const FILTERS = {
  F0100BDD01AAE4000: () => BDD,
  F010049A022BA0000: () => "function (s) { var m = /^(.*)#n#Pos\\[.*?\\](.*?)$/.exec(s); if (m) s = '【' + m[2] + '】' + m[1]; return (" + BDD + ')(s); }',
  F010048101D49E000: (r) => "function (s) { return s.replace(/\\$\\[(.*?)\\$\\/(.*?)\\$\\]/g, '$1').replace(/\\$\\[\\$b\\$(.*?)\\$\\]/g, '$1')" +
    ".replace(/@(.*?)@/g, '$1')" + (r.reg === 9 ? ".split('$d').join('\\n')" : '') + '; }',
  F0100D640254B0000_0: () => "function (s) { if (s !== 'narration') st.name = s.replace(/(.*)>(.*?)<(.*)/g, '$2'); return ''; }",
  F0100D640254B0000_1: () => "function (s) { s = s.replace(/<ruby=(.*?)>(.*?)<\\/ruby>/g, '$2').replace(/<(.*?)>/g, ''); " +
    "if (st.name) { s = '【' + st.name + '】' + s; st.name = ''; } return s; }",
  F010024F024250000: () => closure("var last = '';", "if (s === last) return ''; last = s; " +
    "return s.replace(/@(.*?)@/g, '$1').replace(/\\$K\\(.*?\\)/g, '').split('$(3)').join('リカ');"),
  f0100D8B01D4FA000: () => closure("var last = '';", "var i = s.indexOf('\\x03'); if (i >= 0) s = s.substring(0, i); if (" + ends +
    ") return ''; last = s; return s.split('!!').join('');"),
  F010063C0212BE000: () => "function (s) { return s.split('\\\\n').join('\\n').replace(/【[ 　]*(.*?)[ 　]*】/g, '【$1】'); }",
  F0100B9701BD4E000: () => closure("var last = '';", "if (s.indexOf('\\\\u') >= 0) { last = s; return ''; } s = last + s; last = ''; " +
    "return s.replace(/\\\\\\w/g, '').replace(/#r(.*?)\\|(.*?)#/g, '$1');"),
  F0100B9701BD4E0002: () => closure('var n = 0;', "if (++n % 2 === 0 || s.indexOf('\\\\u') >= 0) return ''; " +
    "return s.replace(/\\\\\\w/g, '').replace(/#r(.*?)\\|(.*?)#/g, '$1').replace(/@\\w/g, '').replace(/【[ 　]*(.*?)[ 　]*】/g, '【$1】');"),
  F01007FD0211DA000: () => closure("var last = '';", "s = s.replace(/<(.*?)>/g, ''); if (s === last) return ''; last = s; return s;"),
  f0100AAD0210B6000_1: () => "function (s) { var t = '', m; while ((m = /\"(.*?)\"/.exec(s))) { t += m[1]; s = s.substring(m.index + m[0].length); } " +
    'return (@f0100AAD0210B6000@)(t); }',
  F01006660233C6000: () => "function (s) { return s === '\\x12' ? '' : s.replace(/<color=.*?>(.*?)<\\/color>/g, '$1'); }",
  F0100D4800C476000: () => 'function (s) { ' + KANA + " s = s.replace(/@v[\\w\\/]+\\./g, '').replace(/@v\\d+/g, '').replace(/@x\\w+\\./g, '')" +
    ".replace(/@s\\d{4}/g, '').replace(/@r(.*?)@(.*?)@/g, '$1').replace(/@t\\d+/g, '').replace(/@[rygnk|]/g, ''); return s.replace(/[$\\uf8f0]/g, ''); }",
  'F0100D4800C476000<1>': () => 'function (s) { ' + KANA + " s = s.replace(/@v[\\/\\d]+\\./g, '').replace(/@b(.*?)\\.@<(.*?)@>/g, '$2').replace(/@v[\\w\\/]+\\./g, '')" +
    ".replace(/@v\\d+/g, '').replace(/@x\\w+\\./g, '').replace(/@s\\d{4}/g, '').replace(/@t\\d+/g, '').replace(/@[rygnk|]/g, ''); return s.replace(/[$\\uf8f0]/g, ''); }",
  f0100AC600EB4C000: () => 'function (s) { ' + KANA + " return s.replace(/\\uf8f0/g, '').replace(/@[ry]/g, '').replace(/@v[\\w\\/]+\\./g, '')" +
    ".replace(/@z\\d+\\./g, '').replace(/@b(.*?)\\.@<(.*?)@>/g, '$2'); }",
  F0100D8B019FC0000: () => "function (s) { var t = s.substring(6, s.length - 1); if (s.indexOf('<name') === 0) return t.replace(/【(.*?)\\/(.*?)】/g, '【$2】'); " +
    "return s.indexOf('<text') === 0 ? t.replace(/\\/ruby:(.*?)&(.*?)\\//g, '$1') : ''; }",
  F0100E9801CAC2000: () => "function (s) { if ((/^[\\x00-\\x7f]*$/.test(s) && s !== '@PlayerName@') || /^\\w+\\/.*$/.test(s)) return ''; " +
    "return s.replace(/<color=#\\w{6}>/g, '').split('</color>').join('').split('　').join('').split('<br>').join('\\n'); }",
  'F0100E9801CAC2000<true>': () => "function (s) { s = s.split('\\n').join(' '); if (/^\\w+\\/.*$/.test(s)) return ''; " +
    "return s.replace(/<color=#\\w{6}>/g, '').split('</color>').join('').split('　').join('').split('<br>').join('\\n'); }",
  F0100EA001A626000: () => "function (s) { s = s.replace(/　*\\n　*/g, ''); if (s === '　　') return ''; " +
    "s = s.replace(/\\$\\{FirstName\\}/g, 'ナーヤ').replace(/#C\\(TR,\\w+\\)/g, '').replace(/#P\\(\\d+,\\d+\\)/g, ''); " +
    "if (s.indexOf('#T') === 0) s = s.replace(/#T2[^#]+/g, '').replace(/#T\\d/g, ''); return s; }",
  F0100AEC013DDA000: DEDUPE,
  F010027100C79A000: DEDUPE,
  F0100B0601852A000: DEDUPE,
  F010015600D814000: () => closure("var last = '';", "s = s.split('\\\\n').join(''); if (s === last) return ''; last = s; return s;"),
  F010001D015260000: () => "function (s) { return s.indexOf('#Key') === 0 ? '' : s.split('#n').join(''); }",
  F01002BB00A662000: () => "function (s) { return s.split('#n').join('').split('　').join('').replace(/#Ruby\\[(.*?),(.*?)\\]/g, '$1').replace(/#(\\w+?)\\[[\\d,\\.]+?\\]/g, ''); }",
  F010027400BD24000: () => closure('var n = 0;', "return n++ % 2 ? '' : s.split('\\n').join('');"),
  F010027400BD24000_1: () => "function (s) { s = s.split('\\n').join(''); return /^[*$\\x18]/.test(s) ? s.substring(1) : s; }",
  f010012601EC54000: () => closure(LRU(5), "return touch(s) ? '' : s.split('\\n').join('');"),
  F010060301588A000: () => closure(LRU(4), "return touch(s) ? '' : s;"),
  F0100AA1013B96000: () => closure(LRU(4), "return touch(s) ? '' : s.split('　').join('');"),
  F010005F00E036000: () => closure(LRU(5) + " var last = '';", 'var again = ' + ends + "; last = s; if (again || touch(s)) return ''; return s.replace(/[㊤㊥㊦]/g, '―');"),
  F010057C020702000: () => "function (s) { return (@F010039F0202BC000@)(s); }",
  f0100D8002067A000: () => closure("var last = '';", "if (s.charAt(0) === 'A' || s === last) return ''; last = s; return (" + BDD + ')(s);'),
  F0100F7700CB82000: () => closure(LRU(10) + " var last = '';", 'if (' + ends + ") return ''; last = s; return touch(s) ? '' : s;"),
  F010027401A2A2000_2: () => closure("var last = '';", 'var again = ' + ends + "; last = s; return again ? '' : (@f0100D2A02101C000@)(s);"),
  F01000EA00B23C000: () => "function (s) { return s.replace(/[`@](.*?)@/g, '$1').replace(/\\$\\[(.*?)\\$\\/(.*?)\\$\\]/g, '$1').replace(/\\$K\\d+(.*?)\\$K\\d+/g, '$1')" +
    ".replace(/\\$A\\d+/g, '').split('$2').join('花').split('$1').join('山田').split('$(3)').join('花'); }",
  F0100509013040000: () => "function (s) { return s.split('^').join(''); }",
  F0100CF90151E0000: () => "function (s) { return s.split('^').join('').replace(/@c\\d/g, '').replace(/@v\\(\\d+\\)/g, ''); }",
  F0100AE90109A2000: () => closure("var last = '';", 'if (' + ends + ") return ''; last = s; return s.replace(/%co[\\de]/g, '');"),
  F0100FB50156E6000_1: () => "function (s) { st.text = s = s.replace(/@v\\(\\d+\\)/g, ''); return s.replace(/@r(.*?)@(.*?)@/g, '$1').split('@n').join(''); }",
  F0100FB50156E6000_2: () => "function (s) { return s === st.text ? '' : s; }",
  F010019C0155D8000_1: () => "function (s) { return s.indexOf('@n') >= 0 ? '' : s; }",
  F010019C0155D8000_2: () => "function (s) { return s.indexOf('@n') < 0 ? '' : s.split('@n').join('').split('%dts').join('').split('%dte').join('').replace(/%rbs(.*?)\\{(.*?)\\}%rbe/g, '$1'); }",
  'F010053F0128DC000<1>': () => "function (s) { return s.split('\\n').join('').replace(/<CLY2>(.*?)<CLNA>([\\s\\S]*)/g, '$1'); }",
  'F010053F0128DC000<2>': () => "function (s) { return s.split('\\n').join('').replace(/<CLY2>(.*?)<CLNA>([\\s\\S]*)/g, '$2'); }",
  F0100FD4016528000: () => closure("var last = '';", 'var again = ' + ends + "; last = s; return again ? '' : s.replace(/@v\\d+/g, '').replace(/@t\\d+/g, '').replace(/@\\w+/g, '');"),
  Fliuxingzhishen: () => 'function (s) { ' + DASHES + ' return s; }',
  F0100B4D019EBE000: () => closure('var n = 0;', "if (n++ % 2) return ''; " + DASHES + ' return s;'),
  F010014A01ADA0000: () => "function (s) { if (s.indexOf('<color=') !== 0) return ''; var p = s.replace(/<color=\\w+>(.*?)<\\/color>/g, '$1').split(','); " +
    "if (p.length !== 4 || p[0].trim() !== 'mes') return ''; " +
    "return '【' + p[1].replace(/（(.*?)）/g, '').replace(/・.*/g, '').trim() + '】' + p[3].split('\\\\n').join('').trim(); }",
  F0100FB301E70A000: () => "function (s) { return s === '\\uc5d0\\u4bad\\x12' ? '' : s; }",
  F0100D7E01E998000: () => "function (s) { return s.replace(/<[^>]*>/g, '').replace(/　*\\n　*/g, ''); }",
};

// A C# string object: its length at +0x10, UTF-16 text at +0x14.
const unity = (r, add) => 'function (regs) { var p = regs[' + r.reg + '].value' + (add ? '.add(' + add + ')' : '') +
  ", n = p.add(16).readU16(); return n ? p.add(20).readUtf16String(n) : ''; }";
const READERS = {
  ReadUnityString: (r) => unity(r, 0),
  T0100B0100E26C000: (r) => unity(r, r.pad === 2 ? 10 : 0),
  // names have 0x1000 in x4: LunaHook keeps them apart, Safir shows them too
  T0100EC30206AE000: () => 'function (regs) { return regs[1].value.readUtf8String(); }',
  // the chapter list at the start is not text: x4 is 0xffff for a message
  t010024F024250000: () => "function (regs) { return (regs[4].value.a & 65535) === 65535 ? regs[8].value.readUtf16String() : ''; }",
  // each place in the script once
  T001005BB019EC0000: () => "(function () { " + LRU(100) + " return function (regs) { if (!(regs[6].value.a & 65535)) return ''; " +
    "var p = regs[3].value; return touch(regs[0].value.a + p.readU16()) ? '' : p.readShiftJisString(); }; })()",
  // x1 points into the text: back to its start
  t0100D8002067A000: () => "function (regs) { var p = regs[1].value, i = 0; while (i < 1024 && p.sub(i).readU8()) i++; return p.sub(i - 1).readUtf8String(); }",
};

// MAGES engine titles: LunaHook's table number -> the 0xDC00 script with the same character table.
const MAGES = {
  0: 'NS_0100978013276000_', // charset_default
  8: 'NS_010061701DB38000_', // charset_IwakuraAria
  9: 'NS_0100A9501759E000_', // charset_9: four bytes per character, as in this script, with its own table
};

module.exports = { FILTERS, READERS, MAGES };
