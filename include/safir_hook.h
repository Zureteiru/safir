#ifndef SAFIR_HOOK_H
#define SAFIR_HOOK_H

/*
 * Text hooks: read the game's own text instead of the screen.
 *
 * The 0xDC00/scripts agent scripts (MIT) name, per game and version, the code addresses
 * where a game handles its text. Safir attaches to the game as a debugger, puts a break
 * instruction at each address, and on a hit runs the script's handler (safir_js.h) to read
 * the string out of game memory.
 *
 * This header is pure C11 (no libnx): the breakpoint state machine works through callbacks,
 * so the host tests drive it with a fake process.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- breakpoints ---- */

/* The break instruction Atmosphère's own debugger (dmnt.gen2) uses: an undefined A64
 * encoding the kernel reports as DebugException_UndefinedInstruction. */
#define SAFIR_HOOK_BRK_A64 0xE7FFFFFFu

/* Debug exception types (svc::DebugException). */
#define SAFIR_DBG_EXC_UNDEFINED_INSTRUCTION 0u
#define SAFIR_DBG_EXC_BREAKPOINT 5u /* also a finished hardware single step */

#define SAFIR_HOOK_MAX_BP 32

typedef struct SafirHookOps {
    void *user;
    /* 0 on success. */
    int (*read)(void *user, uint64_t addr, void *dst, size_t n);
    int (*write)(void *user, uint64_t addr, const void *src, size_t n);
    /* Arms the hardware single step of a stopped thread (the kernel clears it after the step). */
    int (*single_step)(void *user, uint64_t thread_id);
} SafirHookOps;

typedef struct SafirHookBp {
    uint64_t addr;      /* process address of the hooked instruction */
    uint64_t step_tid;  /* thread stepping over the original instruction, 0 = none */
    uint32_t orig;      /* the instruction the break replaced */
    uint32_t id;        /* caller's id (the script's hook key) */
    uint8_t armed;      /* the break instruction is in memory */
    uint8_t rearm;      /* no single step: put the break back later (safir_hook_engine_rearm) */
    uint16_t hot;       /* hits since `since` (safir_hook_engine_busy) */
    uint16_t rest_ms;   /* the last rest; 0 = the hook is calm */
    uint64_t since;
    uint64_t rest_until; /* 0 = no rest */
} SafirHookBp;

/* Each hit stops the game twice. A hook in code that runs without a pause (流行り神 1・2・3パック draws
 * every character again and again) would take the time of the game and of the whole console: after
 * BUSY_HITS hits in less than BUSY_MS it rests, longer each time until it is calm again. */
#define SAFIR_HOOK_BUSY_HITS 600
#define SAFIR_HOOK_BUSY_MS 2000
#define SAFIR_HOOK_REST_MS 500
#define SAFIR_HOOK_REST_MAX_MS 16000

typedef struct SafirHookEngine {
    SafirHookOps ops;
    SafirHookBp bp[SAFIR_HOOK_MAX_BP];
    unsigned n;
    unsigned hits, steps, lost, rests; /* counters for the log */
} SafirHookEngine;

typedef enum SafirHookEvent {
    SAFIR_HOOK_EV_OTHER = 0, /* not ours: the caller restores everything and detaches */
    SAFIR_HOOK_EV_HIT = 1,   /* a hook was reached: read the text, then continue */
    SAFIR_HOOK_EV_STEP = 2,  /* the step over a hooked instruction ended: break put back */
} SafirHookEvent;

void safir_hook_engine_init(SafirHookEngine *e, const SafirHookOps *ops);

/* Writes the break instruction at addr. Returns 0, or -1 (full, duplicate, read or write
 * failed: nothing is changed then). */
int safir_hook_engine_add(SafirHookEngine *e, uint64_t addr, uint32_t id);

/* Classifies a debug exception of a stopped process. On a hit the original instruction is
 * put back and the thread is set to single-step, so the game runs it once; on the step that
 * follows (EV_STEP) the break goes back in. *bp_out gets the breakpoint's index. */
SafirHookEvent safir_hook_engine_exception(SafirHookEngine *e, uint64_t thread_id, uint32_t exc_type,
                                           uint64_t exc_addr, int *bp_out);

/* Puts every original instruction back (call with the process stopped, before detaching). */
void safir_hook_engine_restore_all(SafirHookEngine *e);

/* Without single step a hit leaves the hook off. This puts those breaks back (call with the
 * process stopped, some time after the hit, when the thread has left the instruction). Returns
 * how many were put back. */
unsigned safir_hook_engine_rearm(SafirHookEngine *e);

/* Call at each hit. true: this hook fires too often and rests from now on; the original instruction
 * stays in place until safir_hook_engine_wake() finds the rest over (call it now and then). */
bool safir_hook_engine_busy(SafirHookEngine *e, int bp, uint64_t now_ms);
/* Returns true while a hook rests. */
bool safir_hook_engine_wake(SafirHookEngine *e, uint64_t now_ms);

/* Threads still stepping over a hooked instruction (wait for their events before detaching). */
unsigned safir_hook_engine_pending_steps(const SafirHookEngine *e);

/* Hook addresses in the scripts are emulator addresses (Yuzu: the first module, rtld, at
 * 0x80000000 for 64-bit games). On the console the same modules sit at an ASLR base. */
#define SAFIR_HOOK_EMU_BASE64 0x80000000ull
#define SAFIR_HOOK_EMU_MAIN64 0x80004000ull
static inline uint64_t safir_hook_map_addr(uint64_t emu_addr, uint64_t first_module_base) {
    return first_module_base + (emu_addr - SAFIR_HOOK_EMU_BASE64);
}

/* --------------------------------------------------------------- hooked text ---- */

/* ---- relocations: a hook that moved in a game update (hooks/relocs.txt) ----
 * Line: "<title id> <game version> <script version> <old emu addr> <new emu addr>", hex
 * addresses as in the scripts; '#' starts a comment. The game version gets the script
 * version's handlers, each at its new address; a hook without a line is not armed. */
typedef struct SafirHookReloc {
    char tid[17];
    char ver[24], from[24];
    uint64_t old_emu, new_emu;
} SafirHookReloc;
/* 1 when line is a relocation (r filled). */
int safir_hook_reloc_parse(const char *line, SafirHookReloc *r);

/* One line of hooks/index.txt: "<title id> <script>[ arena=<KB>][ ver=<version>]". arena= marks a
 * script that needs more script memory than SAFIR_JS_ARENA_BYTES; ver= one for that game version
 * only, because the title's plain script does not have it. Returns 0 when the line is not for this
 * title and version, 1 for the plain script, 2 for the version's own (better). ver "" = not known.
 * script and arena_kb are written only when the result is not 0. */
int safir_hook_index_line(const char *line, const char *title, const char *ver, char *script, size_t cap, unsigned *arena_kb);

#define SAFIR_HOOK_TEXT_MAX 640     /* codepoints, all lines */
#define SAFIR_HOOK_JOIN_MS 200      /* pieces closer than this are one message (agent '200+') */
#define SAFIR_HOOK_GROW_MAX 4       /* a game that types its text: characters one step may add to a line */
#define SAFIR_HOOK_KANJI_NAME_MAX 8 /* a kanji-only line this short is kept (a speaker name) */

typedef struct SafirHookText {
    uint32_t cps[SAFIR_HOOK_TEXT_MAX]; /* lines separated by '\n' */
    uint16_t n;
    uint64_t last_ms; /* when the last piece arrived */
    uint32_t seq;     /* +1 every time the text changes */
} SafirHookText;

void safir_hook_text_reset(SafirHookText *t);

/* Adds one string a handler returned (UTF-8). Markup is removed, every line without Japanese
 * is dropped (the English and Chinese passes some games make), a line already in the message
 * is not added twice, a piece that is the last line plus a few characters replaces it (the game
 * types its text), and a piece more than join_ms after the last one starts a new message.
 * Returns true when the text changed. */
bool safir_hook_text_push(SafirHookText *t, const char *utf8, size_t len, uint64_t now_ms, uint32_t join_ms);

/* Cleans one line in place (codepoints): drops control characters and ASCII markup such as
 * <tags>, {tags} and [tags], turns a dash in parts (㊤㊥㊦) into one, trims spaces. Returns the
 * new length. */
size_t safir_hook_clean_line(uint32_t *cps, size_t n);

/* Japanese: has kana, or is a short kanji-only line (a name). */
bool safir_hook_is_japanese(const uint32_t *cps, size_t n);

/* UTF-8 -> codepoints (invalid bytes become U+FFFD). Returns the count written. */
size_t safir_hook_utf8_decode(const char *s, size_t len, uint32_t *out, size_t cap);

/* ------------------------------------------------------------------ Shift-JIS ---- */

/* CP932 -> codepoints. Returns the count written. */
size_t safir_sjis_decode(const uint8_t *s, size_t len, uint32_t *out, size_t cap);
/* One CP932 double-byte character (lead, trail) -> codepoint, 0 when unmapped. */
uint32_t safir_sjis_pair(uint8_t lead, uint8_t trail);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_HOOK_H */
