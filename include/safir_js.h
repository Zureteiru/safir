#ifndef SAFIR_JS_H
#define SAFIR_JS_H

/*
 * Runs a 0xDC00/scripts text-hook script (converted to ES5 by tools/js/build_hook_scripts.js)
 * in MicroQuickJS (libs/mquickjs). The engine lives in one arena the caller gives it: no heap.
 * The agent/Frida API the scripts expect (NativePointer, trans.send, setHook, require...) is
 * assets/hooks/_prelude.js, built on the __* natives here.
 *
 * Built with GCC/Clang only (MicroQuickJS does not compile with MSVC).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "safir_hook.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Spare bytes load_file leaves after a file. */
#define SAFIR_JS_FILE_PAD 32u

typedef struct SafirJsHost {
    void *user;
    /* Game memory (the stopped process). 0 on success. */
    int (*read)(void *user, uint64_t addr, void *dst, size_t n);
    /* A file of the hooks folder (prelude, script, lib*.js): the whole file, or NULL, in a
     * buffer of at least *len + SAFIR_JS_FILE_PAD + 1 bytes (the engine wraps a script in a
     * function scope in place). free_file is called once the engine has parsed it. */
    char *(*load_file)(void *user, const char *name, size_t *len);
    void (*free_file)(void *user, const char *buf);
    /* A string a handler returned (trans.send). */
    void (*emit)(void *user, const char *utf8, size_t len);
    void (*log)(void *user, const char *msg); /* may be NULL */
    uint64_t (*now_ms)(void *user);
} SafirJsHost;

/* The engine's arena on the console. The largest script measured needs 128 KB with a test
 * string; the rest is room for the strings a game sends. */
#define SAFIR_JS_ARENA_BYTES (160u * 1024u)

#define SAFIR_JS_REGS 33 /* x0..x30, sp, pc: libYuzu's buildRegs */

typedef struct SafirJs {
    struct JSContext *ctx;
    SafirJsHost host;
    uint64_t regs[SAFIR_JS_REGS]; /* of the hit being handled */
    unsigned nhooks;
    uint64_t hook_emu[SAFIR_HOOK_MAX_BP]; /* emulator addresses, sorted as the script listed them */
    char err[192];
} SafirJs;

/* The arena must stay valid until safir_js_close. 0 on success. */
int safir_js_open(SafirJs *js, void *arena, size_t arena_bytes, const SafirJsHost *host);

/* Loads the prelude, sets globalThis.gameVer (and __tid, the title ID as 16 hex digits, for
 * scripts that key hooks by title) and runs the game's script. Returns the number of
 * address hooks the script set for that version (0: none, e.g. another version), or -1 with
 * js->err set. Hash-keyed (Ryujinx-only) hooks are skipped. */
int safir_js_load_game(SafirJs *js, const char *prelude, const char *script, const char *game_version,
                       const char *title_id);

/* Runs the handler of hook `hook` (index into hook_emu) with these registers. What it sends
 * goes to host->emit. 0, or -1 with js->err set (a script error: the hit is skipped). */
int safir_js_hit(SafirJs *js, unsigned hook, const uint64_t regs[SAFIR_JS_REGS]);

/* Runs due setTimeout callbacks (call every few tens of ms). */
void safir_js_tick(SafirJs *js);

void safir_js_close(SafirJs *js);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_JS_H */
