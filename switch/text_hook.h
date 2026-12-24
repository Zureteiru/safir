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

#include <stdbool.h>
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
} TextHookCfg;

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
    uint8_t maybe_old; /* a found hook that is true only until the game closes: a line that did not change may be
                        * an old one */
    uint8_t resting;   /* a hook that fires too often is off for a moment: the line may be old or cut */
} TextHookMeta;

size_t text_hook_snapshot_meta(uint32_t *cps, size_t cap, TextHookMeta *meta);
size_t text_hook_snapshot(uint32_t *cps, size_t cap, uint64_t *title, uint32_t *seq);

/* One line on what the hooks are doing ("hooked 3 of 3 (1.0.2)", "no script", ...).
 * *gen changes whenever the line changes. */
void text_hook_status(char *buf, size_t cap, uint32_t *gen);

/* Finds a hook for a game or a game version that no script fits (safir_hook_find.h): the thread
 * searches the game's memory for the line OCR read and keeps the places that also show the next
 * lines. They are saved in hooks/local/found.txt, used from then on, and read about 20 times a
 * second: no break instruction. text_hook_status() tells the user what to do next. */
void text_hook_find(bool on);
/* The search is on and not finished. */
bool text_hook_finding(void);
/* The line on the screen now, after each scan while the search is on. */
void text_hook_find_line(const uint32_t *cps, size_t n);
/* The running game uses a found hook; forget removes it (the script is used again). */
bool text_hook_is_found(void);
void text_hook_forget(void);

/* The last lines of the running game (safir_history.h), hooked or read from the screen; works with
 * the hooks off too. seen: a line a scan read; ignored while the hooks give the text. history: the
 * numbers of the lines kept, [*first, *end), false when there are none for this title. */
void text_hook_history_seen(uint64_t title, const uint32_t *cps, size_t n);
bool text_hook_history(uint64_t title, uint32_t *first, uint32_t *end);
size_t text_hook_history_line(uint32_t id, uint32_t *cps, size_t cap);

/* The game's own name (Japanese when it has one). False: not known (hooks off). */
bool text_hook_game_name(uint64_t title, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
#endif
