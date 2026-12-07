// Safir hook fix (fix server: tools/fixes/safir_fixes.js publish 0100FB7019ADE000; or copy to
// sdmc:/switch/safir/hooks/local/ by hand): Kanon 2.0.0.
// 0xDC00's script has 1.0.0 only. 2.0.0 (Chinese added): the same text hook is at main+0xda2b0
// (masked match of the 1.0.0 function, 52/64), and its calls carry Japanese and Chinese lines,
// so every call is sent and Safir keeps the Japanese one (no-kana lines are dropped). A call's
// buffer can still hold the tail of a longer line in another language: cut at the first ASCII
// letter after CJK text.
var _, _2, _globalThis$gameVer;
var gameVer = '1.0.0';
var _require = require('./libYuzu.js'), setHook = _require.setHook;
var mainHandler = trans.send(handler, '200+');
var allHandler = trans.send(handlerAll, '200+');
var nEnter = 0;
setHook({
  '1.0.0': (_ = {}, _[0x800dc524 - 0x80004000] = mainHandler, _),
  '2.0.0': (_2 = {}, _2[0x800de2b0 - 0x80004000] = allHandler, _2)
}[globalThis.gameVer = (_globalThis$gameVer = globalThis.gameVer) != null ? _globalThis$gameVer : gameVer]);
function handler(regs) {
  if (++nEnter % 2 == 1) return null;
  return regs[0].value.readUtf16String();
}
function handlerAll(regs) {
  var s = regs[0].value.readUtf16String();
  if (!s) return null;
  for (var i = 1; i < s.length; i++) {
    var c = s.charCodeAt(i), p = s.charCodeAt(i - 1);
    if (p >= 0x3000 && ((c >= 0x41 && c <= 0x5A) || (c >= 0x61 && c <= 0x7A))) { s = s.substring(0, i); break; }
  }
  // A Chinese tail (console: 「うぐ…？　くすぐったいよぉ」亚由的头。): after a sentence end,
  // a rest without kana is not Japanese.
  for (var j = 0; j < s.length - 1; j++) {
    var e = s.charCodeAt(j);
    if (e != 0x3002 && e != 0x300D && e != 0x300F && e != 0xFF01 && e != 0xFF1F) continue;
    var kana = false;
    for (var k = j + 1; k < s.length && !kana; k++) {
      var q = s.charCodeAt(k);
      kana = q >= 0x3041 && q <= 0x30FA;
    }
    if (!kana) return s.substring(0, j + 1);
  }
  return s;
}
