/*
 * switch/text_hook.h: text hooks on the console.
 *
 * A background thread finds the running game, loads its 0xDC00 script (sdmc:/switch/safir/hooks)
 * into MicroQuickJS, attaches to the game as a debugger and puts break instructions on the
 * script's hook addresses. Each hit runs the script's handler, and the Japanese text it sends
 * goes into a SafirHookText that the UI thread copies with text_hook_snapshot().
 *
 * The thread never takes the UI's locks: the game is stopped while it handles a hit.
 */
#ifndef SAFIR_TEXT_HOOK_H
#define SAFIR_TEXT_HOOK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TextHookCfg {
    void *arena;        /* SAFIR_JS_ARENA_BYTES, owned by the caller until text_hook_stop() */
    size_t arena_bytes;
    const char *dir;    /* hooks folder with a trailing slash */
    /* Whole-file buffers for the scripts (main_ovl.cpp owns the heap). */
    void *(*alloc)(size_t bytes);
    void (*release)(void *p);
    /* config.ini text_hook_any_version=1: when the script has no addresses for the running
     * version, use its default version's addresses anyway (to test whether they still fit). */
    int any_version;
    /* Fix server (switch/fix_net.h), both off unless the user turns them on: download the
     * running game's signed fix at game start; send a short debug report when its hooks fail. */
    int fix_download;
    int fix_report;
    /* cmd file "restart": called on the hook thread; the overlay loads safir.ovl again. */
    void (*on_restart)(void);
    /* cmd file unattended test controls (all optional). */
    void (*on_show)(void);
    void (*on_unload)(void);
    int (*is_open)(void);
} TextHookCfg;

/* Settings: the two fix server switches, from the next game start on. */
void text_hook_set_online(int download, int report);
/* Detach and attach again (scripts, relocs.txt or fixes changed). The hook thread also does
 * this when sdmc:/switch/safir/cmd says "rehook" (written over FTP while the game runs). */
void text_hook_rehook(void);
/* 1 once after the cmd file said "reload": the UI reads config.ini again. */
int text_hook_take_reload(void);
/* 1 once after the cmd file said "shot": the UI saves its framebuffer (switch/safir/shot.fb). */
int text_hook_take_shot(void);
/* 1 once after the cmd file said "state": the UI writes switch/safir/state.txt. */
int text_hook_take_state(void);
/* 1 once after the cmd file said "hide": the UI hides the overlay. */
int text_hook_take_hide(void);
/* Pending injected HidNpadButton_* mask from cmd file "key <NAME>", 0 if none. */
uint64_t text_hook_take_key(void);
/* The UI thread calls this while the hooks are off (no hook thread): it reads the cmd file
 * itself, at most once every 300 ms, so cmd controls still work while shown. */
void text_hook_poll_cmd(void (*on_restart)(void), void (*on_unload)(void));

/* Starts the thread. 0 on success. */
int text_hook_start(const TextHookCfg *cfg);
/* Detaches from the game (every original instruction back) and joins the thread. */
void text_hook_stop(void);

/* Copies the hooked text of the game running now. Returns the number of code points (0: no
 * text yet). *title gets the game it came from, *seq changes whenever the text changes. */
typedef struct TextHookMeta {
    uint64_t title;
    uint64_t last_ms;
    uint64_t now_ms;
    uint32_t seq;
    uint32_t session_gen;
    uint8_t attached;
} TextHookMeta;

size_t text_hook_snapshot_meta(uint32_t *cps, size_t cap, TextHookMeta *meta);
size_t text_hook_snapshot(uint32_t *cps, size_t cap, uint64_t *title, uint32_t *seq);

/* One line on what the hooks are doing ("hooked 3 of 3 (1.0.2)", "no script", ...).
 * *gen changes whenever the line changes. */
void text_hook_status(char *buf, size_t cap, uint32_t *gen);

#ifdef __cplusplus
}
#endif
#endif
