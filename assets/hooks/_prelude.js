// Safir text hooks: the agent/Frida API the 0xDC00/scripts Switch scripts use, in ES5 for
// MicroQuickJS. Runs before the game's script. Game memory is read through the __* natives
// of core/hookjs/safir_js.c (read only). Copied to assets/hooks/_prelude.js by
// tools/js/build_hook_scripts.js.
var G = globalThis;
var __debug = false;
var console = { log: function (m) { if (__debug) __log(String(m)); }, warn: function (m) { if (__debug) __log(String(m)); },
  error: function (m) { __log(String(m)); }, info: function () {} };
function hexdump() { return ''; }
function send() {}

// ---------- NativePointer / UInt64 (addresses are plain numbers: < 2^53 on the Switch) ----------
function __num(v) {
  if (v === null || v === undefined) return 0;
  if (typeof v === 'object') return v.a !== undefined ? v.a : v.v !== undefined ? v.v : Number(v);
  if (typeof v === 'string') return parseInt(v);
  return v;
}
function __n(n) { return n === undefined || n === null ? -1 : __num(n); }
function NativePointer(v) { this.a = __num(v); }
var NP = NativePointer.prototype;
NP.add = function (n) { return new NativePointer(this.a + __num(n)); };
NP.sub = function (n) { return new NativePointer(this.a - __num(n)); };
NP.and = function (n) { var m = __num(n); return new NativePointer(m >= 0 && m < 4294967296 ? (this.a % 4294967296) & m >>> 0 : this.a); };
NP.shr = function (n) { return new NativePointer(Math.floor(this.a / Math.pow(2, __num(n)))); };
NP.shl = function (n) { return new NativePointer(this.a * Math.pow(2, __num(n))); };
NP.isNull = function () { return this.a === 0; };
NP.equals = function (o) { return this.a === __num(o); };
NP.compare = function (o) { var b = __num(o); return this.a < b ? -1 : this.a > b ? 1 : 0; };
NP.toInt32 = function () { return this.a | 0; };
NP.toUInt32 = function () { return this.a >>> 0; };
NP.toNumber = function () { return this.a; };
NP.toString = function (r) { return (r === 10 ? '' : '0x') + this.a.toString(r || 16); };
NP.toJSON = function () { return this.toString(); };
NP.readU8 = function () { return __ru(this.a, 1); };
NP.readS8 = function () { var v = __ru(this.a, 1); return v > 127 ? v - 256 : v; };
NP.readU16 = function () { return __ru(this.a, 2); };
NP.readS16 = function () { var v = __ru(this.a, 2); return v > 32767 ? v - 65536 : v; };
NP.readU32 = function () { return __ru(this.a, 4); };
NP.readS32 = function () { return __ru(this.a, 4) | 0; };
NP.readU64 = function () { return new UInt64(__ru(this.a, 8)); };
NP.readS64 = NP.readU64;
NP.readPointer = function () { return new NativePointer(__ru(this.a, 8)); };
NP.readFloat = function () { return 0; };
NP.readByteArray = function (n) {
  var b = __rd(this.a, __num(n)), u = new Uint8Array(b.length);
  for (var i = 0; i < b.length; i++) u[i] = b[i];
  return u.buffer;
};
NP.readUtf8String = function (n) { return __rs(this.a, 0, __n(n)); };
NP.readCString = NP.readUtf8String;
NP.readAnsiString = NP.readUtf8String;
NP.readUtf16String = function (n) { return __rs(this.a, 1, __n(n)); };
NP.readUtf32String = function (n) { return __rs(this.a, 2, __n(n)); };
NP.readUtf32StringLE = NP.readUtf32String;
NP.readShiftJisString = function (n) { return __rs(this.a, 3, __n(n)); };
NP.readCustomString = function (enc, n) { return new TextDecoder(enc).decode(this.readByteArray(n > 0 ? n : 512)); };
// Scripts never change the game through Safir: writes do nothing.
NP.writeUtf8String = NP.writeUtf16String = NP.writeU8 = NP.writeU16 = NP.writeU32 = NP.writeU64 =
  NP.writePointer = NP.writeByteArray = function () { return this; };
function UInt64(v) { this.v = __num(v); }
UInt64.prototype.toNumber = function () { return this.v; };
UInt64.prototype.add = function (n) { return new UInt64(this.v + __num(n)); };
UInt64.prototype.sub = function (n) { return new UInt64(this.v - __num(n)); };
UInt64.prototype.and = function (n) { return new UInt64(new NativePointer(this.v).and(n).a); };
UInt64.prototype.shr = function (n) { return new UInt64(Math.floor(this.v / Math.pow(2, __num(n)))); };
UInt64.prototype.toString = function (r) { return this.v.toString(r || 10); };
UInt64.prototype.compare = NP.compare;
UInt64.prototype.equals = NP.equals;
function ptr(v) { return new NativePointer(v); }
function uint64(v) { return new UInt64(v); }
function int64(v) { return new UInt64(v); }
var NULL = new NativePointer(0);
var Memory = {
  readUtf8String: function (p, n) { return ptr(p).readUtf8String(n); },
  readUtf16String: function (p, n) { return ptr(p).readUtf16String(n); },
  readU8: function (p) { return ptr(p).readU8(); },
  readU16: function (p) { return ptr(p).readU16(); },
  readU32: function (p) { return ptr(p).readU32(); },
  readPointer: function (p) { return ptr(p).readPointer(); },
  readByteArray: function (p, n) { return ptr(p).readByteArray(n); }
};

function __bytes(buf) {
  if (buf === null || buf === undefined) return [];
  if (buf instanceof ArrayBuffer) return new Uint8Array(buf);
  if (buf.buffer instanceof ArrayBuffer && !(buf instanceof Uint8Array)) return new Uint8Array(buf.buffer);
  return buf;
}
function __encId(e) {
  e = String(e || 'utf-8').toLowerCase().replace(/[^a-z0-9]/g, '');
  if (e === 'utf16le' || e === 'utf16' || e === 'ucs2') return 1;
  if (e === 'utf32le' || e === 'utf32') return 2;
  if (e === 'shiftjis' || e === 'sjis' || e === 'cp932' || e === 'windows31j' || e === 'xsjis' || e === 'ms932') return 3;
  return 0;
}
function TextDecoder(enc) { this.enc = __encId(enc); this.encoding = String(enc || 'utf-8'); }
TextDecoder.prototype.decode = function (buf) { return __dec(__bytes(buf), this.enc); };
function TextEncoder() { this.encoding = 'utf-8'; }
TextEncoder.prototype.encode = function (s) {
  s = String(s);
  var b = [];
  for (var i = 0; i < s.length; i++) {
    var c = s.charCodeAt(i);
    if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.length) { c = 0x10000 + ((c - 0xD800) << 10) + (s.charCodeAt(++i) - 0xDC00); }
    if (c < 0x80) b.push(c);
    else if (c < 0x800) b.push(0xC0 | c >> 6, 0x80 | c & 63);
    else if (c < 0x10000) b.push(0xE0 | c >> 12, 0x80 | c >> 6 & 63, 0x80 | c & 63);
    else b.push(0xF0 | c >> 18, 0x80 | c >> 12 & 63, 0x80 | c >> 6 & 63, 0x80 | c & 63);
  }
  var u = new Uint8Array(b.length);
  for (var k = 0; k < b.length; k++) u[k] = b[k];
  return u;
};

// ---------- ES6 built-ins MicroQuickJS lacks ----------
function __cp(c) { if (c < 0x10000) return String.fromCharCode(c); c -= 0x10000; return String.fromCharCode(0xD800 + (c >> 10), 0xDC00 + (c & 1023)); }
function __def(o, k, f) { if (!o[k]) o[k] = f; }
var SP = String.prototype, AP = Array.prototype;
__def(SP, 'replaceAll', function (a, b) {
  if (a instanceof RegExp) return this.replace(a.global ? a : new RegExp(a.source, a.flags + 'g'), b);
  return this.split(a).join(typeof b === 'function' ? b(a) : b);
});
__def(SP, 'includes', function (s, i) { return this.indexOf(s, i) >= 0; });
__def(SP, 'startsWith', function (s, i) { i = i || 0; return this.substring(i, i + s.length) === s; });
__def(SP, 'endsWith', function (s) { return this.length >= s.length && this.substring(this.length - s.length) === s; });
__def(SP, 'padStart', function (n, c) { var s = String(this); c = c || ' '; while (s.length < n) s = c + s; return s.slice(-n); });
__def(SP, 'padEnd', function (n, c) { var s = String(this); c = c || ' '; while (s.length < n) s += c; return s.slice(0, n); });
__def(SP, 'trimStart', function () { return this.replace(/^\s+/, ''); });
__def(SP, 'trimEnd', function () { return this.replace(/\s+$/, ''); });
__def(SP, 'trimLeft', SP.trimStart);
__def(SP, 'trimRight', SP.trimEnd);
__def(SP, 'at', function (i) { i = i < 0 ? this.length + i : i; return i >= 0 && i < this.length ? this.charAt(i) : undefined; });
__def(SP, 'codePointAt', function (i) {
  var c = this.charCodeAt(i), d = this.charCodeAt(i + 1);
  return c >= 0xD800 && c < 0xDC00 && d >= 0xDC00 && d < 0xE000 ? (c - 0xD800) * 1024 + d - 0xDC00 + 0x10000 : c;
});
__def(SP, 'matchAll', function (re) {
  var r = new RegExp(re.source, re.flags.indexOf('g') >= 0 ? re.flags : re.flags + 'g'), out = [], m;
  while ((m = r.exec(this)) !== null) { out.push(m); if (m[0] === '') r.lastIndex++; }
  return out;
});
__def(SP, 'normalize', function () { return String(this); });
__def(AP, 'includes', function (v) { return this.indexOf(v) >= 0; });
__def(AP, 'find', function (f) { for (var i = 0; i < this.length; i++) if (f(this[i], i, this)) return this[i]; });
__def(AP, 'findIndex', function (f) { for (var i = 0; i < this.length; i++) if (f(this[i], i, this)) return i; return -1; });
__def(AP, 'findLast', function (f) { for (var i = this.length - 1; i >= 0; i--) if (f(this[i], i, this)) return this[i]; });
__def(AP, 'fill', function (v, s, e) { s = s || 0; e = e === undefined ? this.length : e; for (var i = s; i < e; i++) this[i] = v; return this; });
__def(AP, 'at', function (i) { return this[i < 0 ? this.length + i : i]; });
__def(AP, 'flat', function () { var o = []; for (var i = 0; i < this.length; i++) o = o.concat(this[i]); return o; });
__def(AP, 'keys', function () { var o = []; for (var i = 0; i < this.length; i++) o.push(i); return o; });
__def(AP, 'entries', function () { var o = []; for (var i = 0; i < this.length; i++) o.push([i, this[i]]); return o; });
__def(String, 'fromCodePoint', function () { var s = ''; for (var i = 0; i < arguments.length; i++) s += __cp(arguments[i]); return s; });
__def(String, 'raw', function (t) { return t.raw ? t.raw.join('') : String(t); });
__def(Array, 'from', function (x, f) {
  var o = [];
  if (x === null || x === undefined) return o;
  if (typeof x === 'string') x = __iter(x); else if (x.__items) x = x.__items();
  for (var i = 0; i < x.length; i++) o.push(f ? f(x[i], i) : x[i]);
  return o;
});
__def(Array, 'of', function () { return AP.slice.call(arguments); });
__def(Object, 'assign', function (t) { for (var i = 1; i < arguments.length; i++) { var s = arguments[i]; if (s) for (var k in s) if (s.hasOwnProperty(k)) t[k] = s[k]; } return t; });
__def(Object, 'entries', function (o) { var r = []; for (var k in o) if (o.hasOwnProperty(k)) r.push([k, o[k]]); return r; });
__def(Object, 'values', function (o) { var r = []; for (var k in o) if (o.hasOwnProperty(k)) r.push(o[k]); return r; });
__def(Object, 'freeze', function (o) { return o; });
__def(Object, 'getOwnPropertyNames', Object.keys);
__def(Number, 'isInteger', function (v) { return typeof v === 'number' && Math.floor(v) === v; });
__def(Number, 'isNaN', function (v) { return v !== v; });
function Map(init) { this.k = []; this.v = []; if (init) { init = __iter(init); for (var i = 0; i < init.length; i++) this.set(init[i][0], init[i][1]); } }
Map.prototype.get = function (k) { var i = this.k.indexOf(k); return i < 0 ? undefined : this.v[i]; };
Map.prototype.set = function (k, v) { var i = this.k.indexOf(k); if (i < 0) { this.k.push(k); this.v.push(v); } else this.v[i] = v; return this; };
Map.prototype.has = function (k) { return this.k.indexOf(k) >= 0; };
Map.prototype['delete'] = function (k) { var i = this.k.indexOf(k); if (i < 0) return false; this.k.splice(i, 1); this.v.splice(i, 1); return true; };
Map.prototype.clear = function () { this.k = []; this.v = []; };
Map.prototype.forEach = function (f) { for (var i = 0; i < this.k.length; i++) f(this.v[i], this.k[i], this); };
Map.prototype.keys = function () { return this.k.slice(); };
Map.prototype.values = function () { return this.v.slice(); };
Map.prototype.entries = Map.prototype.__items = function () { var r = []; for (var i = 0; i < this.k.length; i++) r.push([this.k[i], this.v[i]]); return r; };
Object.defineProperty(Map.prototype, 'size', { get: function () { return this.k.length; } });
function Set(init) { this.k = []; if (init) { init = __iter(init); for (var i = 0; i < init.length; i++) this.add(init[i]); } }
Set.prototype.add = function (v) { if (this.k.indexOf(v) < 0) this.k.push(v); return this; };
Set.prototype.has = function (v) { return this.k.indexOf(v) >= 0; };
Set.prototype['delete'] = function (v) { var i = this.k.indexOf(v); if (i < 0) return false; this.k.splice(i, 1); return true; };
Set.prototype.clear = function () { this.k = []; };
Set.prototype.forEach = function (f) { for (var i = 0; i < this.k.length; i++) f(this.k[i], this.k[i], this); };
Set.prototype.values = Set.prototype.keys = Set.prototype.__items = function () { return this.k.slice(); };
Object.defineProperty(Set.prototype, 'size', { get: function () { return this.k.length; } });
var WeakMap = Map;
// for...of runs only over arrays in MicroQuickJS: the build step wraps every source in __iter().
function __iter(x) {
  if (x === null || x === undefined) return [];
  if (typeof x === 'string') {
    var o = [], i = 0;
    while (i < x.length) { var c = x.codePointAt(i); o.push(__cp(c)); i += c > 0xFFFF ? 2 : 1; }
    return o;
  }
  if (x.__items) return x.__items();
  if (x instanceof Array) return x;
  if (typeof x.length === 'number') { var r = []; for (var k = 0; k < x.length; k++) r.push(x[k]); return r; }
  return Object.keys(x);
}
var Process = { arch: 'arm64', platform: 'switch', pointerSize: 8,
  enumerateModules: function () { return [{ name: 'main', base: ptr(0), size: 0, path: '' }]; },
  findModuleByName: function () { return null; }, getCurrentThreadId: function () { return 1; } };
var Interceptor = { attach: function () { return { detach: function () {} }; } };

// ---------- timers (run by safir_js_tick) ----------
var __timers = [], __timerId = 0;
function setTimeout(f, ms) { __timerId++; __timers.push({ id: __timerId, f: f, t: __now() + (ms || 0) }); return __timerId; }
function clearTimeout(id) { for (var i = 0; i < __timers.length; i++) if (__timers[i].id === id) { __timers.splice(i, 1); return; } }
var setInterval = setTimeout, clearInterval = clearTimeout;
function __tick() {
  var now = __now();
  for (var i = 0; i < __timers.length; i++) {
    if (__timers[i].t <= now) { var f = __timers[i].f; __timers.splice(i, 1); i--; try { f(); } catch (e1) { console.error('timer: ' + e1.message); } }
  }
}

// ---------- agent runtime: bind_, trans, setHook, require ----------
Function.prototype.bind_ = function (thiz) {
  var f = this, extra = AP.slice.call(arguments, 1);
  return function () { return f.apply(thiz === null ? this : thiz, AP.slice.call(arguments).concat(extra)); };
};
var __replacers = [];
function __send(s) {
  if (s === null || s === undefined || s === '') return;
  s = String(s);
  for (var i = 0; i < __replacers.length; i++) { var r = __replacers[i](s); if (typeof r === 'string') s = r; }
  if (s !== '') __emit(s);
}
var trans = {
  send: function (h) {
    return function () { var s = h.apply(this, arguments); __send(s); return s; };
  },
  replace: function (f) { __replacers.push(f); }
};
G.trans = trans;

var __hookKeys = [], __hookFns = [];
function __addHook(emu, f) {
  for (var i = 0; i < __hookKeys.length; i++) if (__hookKeys[i] === emu) { __hookFns[i] = f; return; }
  __hookKeys.push(emu); __hookFns.push(f);
}
function __addHooks(obj) {
  for (var key in obj) {
    if (!obj.hasOwnProperty(key)) continue;
    if (key.charAt(0) === 'H') continue; // Ryujinx code-hash hooks: not an address
    if (key.substring(0, 4) === '0100') { // { titleId: { offset: handler } }
      if (G.__tid && key.toUpperCase() !== G.__tid) continue;
      var inner = obj[key];
      for (var k2 in inner) if (inner.hasOwnProperty(k2)) __addHook(parseInt(k2) + 0x80004000, inner[k2]);
      continue;
    }
    if (typeof obj[key] === 'function') __addHook(parseInt(key) + 0x80004000, obj[key]);
  }
}
var libYuzu = {
  setHook: function (object, dfVer) {
    if (dfVer !== undefined && object) object = object[dfVer];
    if (object) __addHooks(object);
  },
  isVirtual: true
};
libYuzu.setHookEmu = libYuzu.setHook;
// libUI.js is the PC tool's settings window: no window here. Scripts read ui.config, which
// takes each option's defaultValue when the script calls ui.open().
var libUI = {
  config: {},
  options: [],
  open: function () {
    for (var i = 0; i < this.options.length; i++) {
      var o = this.options[i];
      if (o && o.id !== undefined && this.config[o.id] === undefined) this.config[o.id] = o.defaultValue;
    }
    var done = { then: function (f) { if (f) f(); return done; }, catch: function () { return done; } };
    return done;
  }
};
function __hookCount() { return __hookKeys.length; }
function __hookAddr(i) { return __hookKeys[i]; }
function __hit(i) {
  var regs = [];
  for (var r = 0; r < 33; r++) { var v = __reg(r); regs.push({ value: new NativePointer(v), vm: v, _vm: v, save: function () { return this; } }); }
  var thiz = { context: { pc: __hookKeys[i], lr: regs[30], fp: regs[29], sp: regs[31] }, returnAddress: regs[30].vm };
  __hookFns[i].call(thiz, regs);
}

var __libs = {};
var module = { exports: {} }, exports = module.exports;
function require(name) {
  var base = String(name).replace(/^.*[\/\\]/, '');
  base = base.replace(/[^A-Za-z0-9._-]/g, '_'); // file names are ASCII-only (build_hook_scripts.js)
  if (base === 'libYuzu.js' || base === 'libRyujinx.js' || base === 'libRyujinx.cjs') return libYuzu;
  if (base === 'libUI.js') return libUI;
  if (__libs[base]) return __libs[base];
  var saveM = module, saveE = exports;
  module = { exports: {} }; exports = module.exports;
  try { __load(base); } finally { var r = module.exports; module = saveM; exports = saveE; }
  __libs[base] = r;
  return r;
}
