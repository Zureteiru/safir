/*
 * Text-hook scripts in MicroQuickJS (include/safir_js.h). The natives below are the only way
 * a script touches the game: reads through host->read, never writes.
 */
#include "safir_js.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "mquickjs.h"

static SafirJs *js_of(JSContext *ctx) { return (SafirJs *)JS_GetContextOpaque(ctx); }

static void js_logf(SafirJs *js, const char *fmt, const char *a) {
    if (!js->host.log) return;
    char m[224];
    snprintf(m, sizeof(m), fmt, a);
    js->host.log(js->host.user, m);
}

static uint64_t arg_u64(JSContext *ctx, JSValue v) {
    double d = 0;
    if (JS_ToNumber(ctx, &d, v)) return 0;
    if (d < 0) return (uint64_t)(int64_t)d;
    return (uint64_t)d;
}

static int arg_int(JSContext *ctx, JSValue v, int dflt) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return dflt;
    int r = dflt;
    if (JS_ToInt32Sat(ctx, &r, v)) return dflt;
    return r;
}

static JSValue throw_av(JSContext *ctx, uint64_t addr) {
    return JS_ThrowTypeError(ctx, "access violation at 0x%llx", (unsigned long long)addr);
}

/* Reads up to n bytes; a read that crosses into an unmapped page returns what came before. */
static size_t read_some(SafirJs *js, uint64_t addr, uint8_t *dst, size_t n) {
    if (js->host.read(js->host.user, addr, dst, n) == 0) return n;
    size_t got = 0;
    while (got < n) {
        size_t chunk = 0x1000 - (size_t)((addr + got) & 0xFFF);
        if (chunk > n - got) chunk = n - got;
        if (js->host.read(js->host.user, addr + got, dst + got, chunk) != 0) break;
        got += chunk;
    }
    return got;
}

/* __ru(addr, size): unsigned little-endian 1/2/4/8-byte value (8 bytes as a double). */
static JSValue js_safir_ru(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    SafirJs *js = js_of(ctx);
    const uint64_t a = arg_u64(ctx, argv[0]);
    int size = argc > 1 ? arg_int(ctx, argv[1], 4) : 4;
    if (size != 1 && size != 2 && size != 4 && size != 8) size = 4;
    uint8_t b[8] = { 0 };
    if (js->host.read(js->host.user, a, b, (size_t)size) != 0) return throw_av(ctx, a);
    uint64_t v = 0;
    for (int i = size - 1; i >= 0; --i) v = (v << 8) | b[i];
    if (size == 8) return JS_NewFloat64(ctx, (double)v);
    return JS_NewFloat64(ctx, (double)(uint32_t)v);
}

/* __rd(addr, n): n bytes as an Array of numbers (n <= 4096). */
static JSValue js_safir_rd(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    (void)argc;
    SafirJs *js = js_of(ctx);
    const uint64_t a = arg_u64(ctx, argv[0]);
    int n = arg_int(ctx, argv[1], 0);
    if (n < 0) n = 0;
    if (n > 4096) n = 4096;
    uint8_t buf[4096];
    if (n && js->host.read(js->host.user, a, buf, (size_t)n) != 0) return throw_av(ctx, a);
    JSGCRef arr_ref;
    JSValue *arr = JS_PushGCRef(ctx, &arr_ref);
    *arr = JS_NewArray(ctx, n);
    if (JS_IsException(*arr)) { JS_PopGCRef(ctx, &arr_ref); return JS_EXCEPTION; }
    for (int i = 0; i < n; ++i) {
        JSValue r = JS_SetPropertyUint32(ctx, *arr, (uint32_t)i, JS_NewInt32(ctx, buf[i]));
        if (JS_IsException(r)) { JS_PopGCRef(ctx, &arr_ref); return JS_EXCEPTION; }
    }
    return JS_PopGCRef(ctx, &arr_ref);
}

/* Codepoints -> UTF-8 (a lone surrogate is kept as a 3-byte sequence). */
static size_t put_utf8(char *o, size_t cap, size_t w, uint32_t c) {
    if (c < 0x80) { if (w + 1 > cap) return cap + 1; o[w++] = (char)c; }
    else if (c < 0x800) { if (w + 2 > cap) return cap + 1; o[w++] = (char)(0xC0 | c >> 6); o[w++] = (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) { if (w + 3 > cap) return cap + 1; o[w++] = (char)(0xE0 | c >> 12); o[w++] = (char)(0x80 | (c >> 6 & 63)); o[w++] = (char)(0x80 | (c & 63)); }
    else { if (w + 4 > cap) return cap + 1; o[w++] = (char)(0xF0 | c >> 18); o[w++] = (char)(0x80 | (c >> 12 & 63)); o[w++] = (char)(0x80 | (c >> 6 & 63)); o[w++] = (char)(0x80 | (c & 63)); }
    return w;
}

enum { ENC_UTF8 = 0, ENC_UTF16 = 1, ENC_UTF32 = 2, ENC_SJIS = 3 };

/* Bytes -> JS string. Stops at the first NUL unit when stop_nul. */
static JSValue decode_bytes(JSContext *ctx, const uint8_t *b, size_t n, int enc, bool stop_nul) {
    char out[4096 * 3 + 8];
    const size_t cap = sizeof(out) - 1;
    size_t w = 0;
    if (enc == ENC_UTF8) {
        size_t len = n;
        if (stop_nul) { const uint8_t *z = memchr(b, 0, n); if (z) len = (size_t)(z - b); }
        return JS_NewStringLen(ctx, (const char *)b, len);
    } else if (enc == ENC_UTF16) {
        for (size_t i = 0; i + 1 < n; i += 2) {
            uint32_t c = (uint32_t)b[i] | (uint32_t)b[i + 1] << 8;
            if (c == 0 && stop_nul) break;
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < n) {
                const uint32_t d = (uint32_t)b[i + 2] | (uint32_t)b[i + 3] << 8;
                if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i += 2; }
            }
            w = put_utf8(out, cap, w, c);
            if (w > cap) { w = cap; break; }
        }
    } else if (enc == ENC_UTF32) {
        for (size_t i = 0; i + 3 < n; i += 4) {
            uint32_t c = (uint32_t)b[i] | (uint32_t)b[i + 1] << 8 | (uint32_t)b[i + 2] << 16 | (uint32_t)b[i + 3] << 24;
            if (c == 0 && stop_nul) break;
            if (c > 0x10FFFF) c = 0xFFFD;
            w = put_utf8(out, cap, w, c);
            if (w > cap) { w = cap; break; }
        }
    } else {
        for (size_t i = 0; i < n;) {
            uint32_t c = b[i];
            if (c == 0 && stop_nul) break;
            if (c < 0x80) i++;
            else if (c >= 0xA1 && c <= 0xDF) { c = 0xFF61u + (c - 0xA1u); i++; }
            else if (i + 1 < n && safir_sjis_pair(b[i], b[i + 1])) { c = safir_sjis_pair(b[i], b[i + 1]); i += 2; }
            else { c = 0xFFFD; i++; }
            w = put_utf8(out, cap, w, c);
            if (w > cap) { w = cap; break; }
        }
    }
    return JS_NewStringLen(ctx, out, w);
}

/* __rs(addr, enc, maxUnits): a string from game memory. maxUnits < 0: up to the NUL unit
 * (at most 4 KB); otherwise at most maxUnits units, still stopping at a NUL. */
static JSValue js_safir_rs(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    SafirJs *js = js_of(ctx);
    const uint64_t a = arg_u64(ctx, argv[0]);
    const int enc = argc > 1 ? arg_int(ctx, argv[1], 0) : 0;
    const int max_units = argc > 2 ? arg_int(ctx, argv[2], -1) : -1;
    const size_t unit = enc == ENC_UTF16 ? 2 : enc == ENC_UTF32 ? 4 : 1;
    uint8_t buf[4096];
    size_t want = sizeof(buf);
    if (max_units >= 0 && (size_t)max_units * unit < want) want = (size_t)max_units * unit;
    if (want == 0) return JS_NewStringLen(ctx, "", 0);
    /* Read in growing steps so a short string near the end of a mapping still reads. */
    size_t got = 0;
    for (size_t step = 256; got < want; step *= 2) {
        size_t chunk = step < want - got ? step : want - got;
        size_t r = read_some(js, a + got, buf + got, chunk);
        got += r;
        if (r < chunk) break;
        bool nul = false;
        for (size_t i = got - r; i + unit <= got; i += unit) {
            if ((i % unit) != 0) continue;
            size_t z = 0;
            while (z < unit && buf[i + z] == 0) z++;
            if (z == unit) { nul = true; break; }
        }
        if (nul) break;
    }
    if (got == 0) return throw_av(ctx, a);
    return decode_bytes(ctx, buf, got - got % unit, enc, true);
}

/* __dec(bytes, enc): decode an Array/typed array of bytes (TextDecoder). */
static JSValue js_safir_dec(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    uint8_t buf[4096];
    const int enc = argc > 1 ? arg_int(ctx, argv[1], 0) : 0;
    JSValue lenv = JS_GetPropertyStr(ctx, argv[0], "length");
    int n = arg_int(ctx, lenv, 0);
    if (n < 0) n = 0;
    if (n > (int)sizeof(buf)) n = (int)sizeof(buf);
    for (int i = 0; i < n; ++i) buf[i] = (uint8_t)arg_int(ctx, JS_GetPropertyUint32(ctx, argv[0], (uint32_t)i), 0);
    return decode_bytes(ctx, buf, (size_t)n, enc, false);
}

/* __reg(i): register i of the hit (x0..x30, 31 = sp, 32 = pc). */
static JSValue js_safir_reg(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    (void)argc;
    SafirJs *js = js_of(ctx);
    const int i = arg_int(ctx, argv[0], 0);
    if (i < 0 || i >= SAFIR_JS_REGS) return JS_NewFloat64(ctx, 0);
    return JS_NewFloat64(ctx, (double)js->regs[i]);
}

static JSValue js_safir_emit(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    (void)argc;
    SafirJs *js = js_of(ctx);
    JSCStringBuf sb;
    size_t len = 0;
    const char *s = JS_ToCStringLen(ctx, &len, argv[0], &sb);
    if (s && len) js->host.emit(js->host.user, s, len);
    return JS_UNDEFINED;
}

static JSValue js_safir_log(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    SafirJs *js = js_of(ctx);
    if (!js->host.log || argc < 1) return JS_UNDEFINED;
    JSCStringBuf sb;
    size_t len = 0;
    const char *s = JS_ToCStringLen(ctx, &len, argv[0], &sb);
    if (s) js_logf(js, "js: %.200s", s);
    return JS_UNDEFINED;
}

/* Game scripts and their libraries run in a function scope of their own, as modules did in the
 * scripts' original runtime: a script's top-level "var gameVer = '1.0.0'" (its default) must not
 * overwrite the version Safir set for the running game (console 2026-12-07: Kanon 2.0.0 got the
 * 1.0.0 hook address). buf holds len bytes of the file and SAFIR_JS_FILE_PAD spare bytes. */
static JSValue eval_scoped(JSContext *ctx, char *buf, size_t len, const char *name) {
    static const char head[] = "(function(){";
    static const char tail[] = "\n}).call(this);";
    const size_t h = sizeof(head) - 1, t = sizeof(tail) - 1;
    memmove(buf + h, buf, len);
    memcpy(buf, head, h);
    memcpy(buf + h + len, tail, t);
    buf[h + len + t] = 0;
    return JS_Eval(ctx, buf, h + len + t, name, JS_EVAL_REPL | JS_EVAL_STRIP_COL);
}

/* __load(name): runs a file of the hooks folder in the global scope (require). */
static JSValue js_safir_load(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    (void)argc;
    SafirJs *js = js_of(ctx);
    JSCStringBuf sb;
    char name[96];
    const char *s = JS_ToCString(ctx, argv[0], &sb);
    if (!s) return JS_EXCEPTION;
    snprintf(name, sizeof(name), "%s", s);
    size_t len = 0;
    char *buf = js->host.load_file(js->host.user, name, &len);
    if (!buf) return JS_ThrowTypeError(ctx, "cannot load %s", name);
    JSValue r = eval_scoped(ctx, buf, len, name);
    js->host.free_file(js->host.user, buf);
    return r;
}

static JSValue js_performance_now(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    (void)argc;
    (void)argv;
    SafirJs *js = js_of(ctx);
    return JS_NewFloat64(ctx, (double)js->host.now_ms(js->host.user));
}

static JSValue js_date_now(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    return js_performance_now(ctx, this_val, argc, argv);
}

static JSValue js_date_constructor(JSContext *ctx, JSValue *this_val, int argc, JSValue *argv) {
    (void)this_val;
    double val;
    argc &= ~FRAME_CF_CTOR;
    if (argc == 0) {
        val = (double)js_of(ctx)->host.now_ms(js_of(ctx)->host.user);
    } else if (argc == 1 && JS_IsNumber(ctx, argv[0])) {
        if (JS_ToNumber(ctx, &val, argv[0])) return JS_EXCEPTION;
    } else {
        return JS_ThrowTypeError(ctx, "unsupported Date() parameter");
    }
    return JS_NewDate(ctx, val);
}

#include "safir_js_stdlib.h"

/* ------------------------------------------------------------------ host side ---- */

static void set_err_from_exception(SafirJs *js, const char *what) {
    JSValue ex = JS_GetException(js->ctx);
    JSCStringBuf sb;
    const char *s = NULL;
    if (JS_IsError(js->ctx, ex)) {
        JSValue m = JS_GetPropertyStr(js->ctx, ex, "message");
        s = JS_ToCString(js->ctx, m, &sb);
    } else {
        s = JS_ToCString(js->ctx, ex, &sb);
    }
    snprintf(js->err, sizeof(js->err), "%s: %.160s", what, s ? s : "exception");
}

/* Calls global function `name` with up to 2 int arguments. */
static JSValue call_global(SafirJs *js, const char *name, int argc, int a0, int a1) {
    JSContext *ctx = js->ctx;
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue f = JS_GetPropertyStr(ctx, g, name);
    if (!JS_IsFunction(ctx, f)) return JS_ThrowTypeError(ctx, "%s is not a function", name);
    if (JS_StackCheck(ctx, (uint32_t)argc + 2)) return JS_EXCEPTION;
    if (argc > 1) JS_PushArg(ctx, JS_NewInt32(ctx, a1));
    if (argc > 0) JS_PushArg(ctx, JS_NewInt32(ctx, a0));
    JS_PushArg(ctx, f);
    JS_PushArg(ctx, JS_NULL);
    return JS_Call(ctx, argc);
}

int safir_js_open(SafirJs *js, void *arena, size_t arena_bytes, const SafirJsHost *host) {
    memset(js, 0, sizeof(*js));
    js->host = *host;
    js->ctx = JS_NewContext(arena, arena_bytes, &safir_js_stdlib);
    if (!js->ctx) {
        snprintf(js->err, sizeof(js->err), "JS engine: arena of %zu bytes too small", arena_bytes);
        return -1;
    }
    JS_SetContextOpaque(js->ctx, js);
    return 0;
}

/* scoped: a game script (its own function scope); else the prelude (global). */
static int eval_file(SafirJs *js, const char *name, bool scoped) {
    size_t len = 0;
    char *buf = js->host.load_file(js->host.user, name, &len);
    if (!buf) {
        snprintf(js->err, sizeof(js->err), "cannot read %s", name);
        return -1;
    }
    JSValue r = scoped ? eval_scoped(js->ctx, buf, len, name)
                       : JS_Eval(js->ctx, buf, len, name, JS_EVAL_REPL | JS_EVAL_STRIP_COL);
    js->host.free_file(js->host.user, buf);
    if (JS_IsException(r)) {
        set_err_from_exception(js, name);
        return -1;
    }
    return 0;
}

int safir_js_load_game(SafirJs *js, const char *prelude, const char *script, const char *game_version,
                       const char *title_id) {
    if (!js->ctx) return -1;
    if (eval_file(js, prelude, false) != 0) return -1;
    JSContext *ctx = js->ctx;
    JSValue g = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, g, "gameVer", game_version && game_version[0] ? JS_NewString(ctx, game_version) : JS_UNDEFINED);
    JS_SetPropertyStr(ctx, g, "__tid", JS_NewString(ctx, title_id ? title_id : ""));
    if (eval_file(js, script, true) != 0) return -1;
    /* __hookCount() / __hookAddr(i): the emulator addresses setHook collected. */
    JSValue n = call_global(js, "__hookCount", 0, 0, 0);
    if (JS_IsException(n)) { set_err_from_exception(js, "hooks"); return -1; }
    int count = 0;
    JS_ToInt32(ctx, &count, n);
    js->nhooks = 0;
    for (int i = 0; i < count && js->nhooks < SAFIR_HOOK_MAX_BP; ++i) {
        JSValue a = call_global(js, "__hookAddr", 1, i, 0);
        if (JS_IsException(a)) { set_err_from_exception(js, "hooks"); return -1; }
        double d = 0;
        JS_ToNumber(ctx, &d, a);
        js->hook_emu[js->nhooks++] = (uint64_t)d;
    }
    return (int)js->nhooks;
}

int safir_js_hit(SafirJs *js, unsigned hook, const uint64_t regs[SAFIR_JS_REGS]) {
    if (!js->ctx || hook >= js->nhooks) return -1;
    memcpy(js->regs, regs, sizeof(js->regs));
    JSValue r = call_global(js, "__hit", 1, (int)hook, 0);
    if (JS_IsException(r)) {
        set_err_from_exception(js, "handler");
        return -1;
    }
    return 0;
}

void safir_js_tick(SafirJs *js) {
    if (!js->ctx) return;
    JSValue r = call_global(js, "__tick", 0, 0, 0);
    if (JS_IsException(r)) set_err_from_exception(js, "timer");
}

void safir_js_close(SafirJs *js) {
    if (js->ctx) JS_FreeContext(js->ctx);
    js->ctx = NULL;
}
