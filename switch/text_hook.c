/*
 * switch/text_hook.c: the text-hook thread (switch/text_hook.h).
 *
 * One game at a time:
 *   1. the application's process and title; its version from the control data (NACP);
 *   2. index.txt gives the title's script; MicroQuickJS runs the prelude and the script, which
 *      lists the hook addresses (emulator addresses) for that version;
 *   3. attach as a debugger (the game stops), find the first code module, map every hook to
 *      it, write the break instructions, continue;
 *   4. on a hit: registers -> the script's handler -> text; the engine single-steps the
 *      original instruction and puts the break back;
 *   5. when the game quits, or on exit: stop the game, put every instruction back, detach.
 * Any exception that is not ours (a crash in the game) detaches at once, so the game crashes
 * exactly as it would without Safir.
 */
#include <switch.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "fix_net.h"
#include "safir_fix.h"
#include "safir_fix_pubkey.h"
#include "safir_history.h"
#include "safir_hook.h"
#include "safir_hook_find.h"
#include "safir_js.h"
#include "safir_text.h"
#include "text_hook.h"

#define CONTINUE_FLAGS (1u | 2u | 4u) /* ExceptionHandled | EnableExceptionEvent | ContinueAll */
#define SINGLE_STEP_SET (1u << 30)
#define SINGLE_STEP_CLEAR (1u << 31)
#define REARM_MS 40u /* no single step: the break goes back in after this */
#define STACK_BYTES (64u * 1024u)
#define HOOK_PRIO 0x2C
#define MAX_PATHS SAFIR_FIND_MAX_FOUND

typedef struct {
    TextHookCfg cfg;
    Thread thread;
    bool started;
    volatile bool quit;

    Mutex mx; /* guards text, text_title, attached, session_gen, status, status_gen, hist, name, name_title */
    char name[128]; /* the game's own name, for Anki cards */
    u64 name_title;
    SafirHookText text;
    u64 text_title;
    u32 session_gen;
    bool attached;
    char status[320];
    u32 status_gen;
    SafirHistory hist; /* also the lines read from the screen (text_hook_history_seen) */

    /* hook thread only */
    Handle dbg;
    u64 pid, title, base;
    u64 failed_pid; /* nothing to hook in this process: wait for another one */
    SafirHookEngine eng;
    SafirJs js;
    bool js_open;
    u64 rearm_at;
    u64 hit_title; /* the title emit() files text under */
    unsigned js_errors;
    u32 end_exc; /* the exception that ended the session, 0 = the game closed */
    char *fix_buf;             /* the title's verified fix file, only while attach() loads the script */
    const char *fix_body;
    size_t fix_body_len;
    char fix_note[96]; /* Local signature check result. */
    char ver[24];              /* the attached game's version */
    char tid[17];
    SafirTextPath paths[MAX_PATHS]; /* a found hook: these places are read, no script runs */
    unsigned npaths;
    u64 heap;
    u32 poll_hash, taken_hash; /* the text at the last poll, and the last one passed on */

    /* the search, guarded by mx */
    bool find_on, forget, is_found, temporary;
    bool resting;  /* a hook fires too often and is off for a moment */
    bool again;    /* found.txt: this game needs a new search at each start */
    bool unproven; /* found.txt: paths that this start of the game has to prove */
    bool by_itself; /* the search starts with the game: the user did not ask for it */
    u64 again_pid; /* the game that search was started for */
    uint32_t find_cps[SAFIR_FIND_LINE];
    unsigned find_n;
    u32 find_seq;
} TextHookState;

static TextHookState g;

static u64 now_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000ULL; }

static void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_status(const char *fmt, ...) {
    char b[sizeof(g.status)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    mutexLock(&g.mx);
    const bool changed = strcmp(b, g.status) != 0;
    if (changed) {
        memcpy(g.status, b, sizeof(b));
        g.status_gen++;
    }
    mutexUnlock(&g.mx);
}

/* ---- the debugged process ---- */
static int proc_read(void *user, uint64_t addr, void *dst, size_t n) {
    (void)user;
    if (g.dbg == INVALID_HANDLE) return -1;
    if (R_SUCCEEDED(svcReadDebugProcessMemory(dst, g.dbg, addr, n))) return 0;
    /* A script that reads an absolute emulator address: the same place in the module. */
    if (g.base && addr >= SAFIR_HOOK_EMU_BASE64 && addr < SAFIR_HOOK_EMU_BASE64 + 0x40000000ull &&
        R_SUCCEEDED(svcReadDebugProcessMemory(dst, g.dbg, safir_hook_map_addr(addr, g.base), n)))
        return 0;
    return -1;
}
static int proc_write(void *user, uint64_t addr, const void *src, size_t n) {
    (void)user;
    return R_SUCCEEDED(svcWriteDebugProcessMemory(g.dbg, src, addr, n)) ? 0 : -1;
}
static int proc_step(void *user, uint64_t tid) {
    (void)user;
    ThreadContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    return R_SUCCEEDED(svcSetDebugThreadContext(g.dbg, tid, &ctx, SINGLE_STEP_SET)) ? 0 : -1;
}

/* Locally installed signed file (sdmc:/config/safir/fixes/<tid>.fix). */
static void fix_drop(void) {
    if (g.fix_buf) g.cfg.release(g.fix_buf);
    g.fix_buf = NULL;
    g.fix_body = NULL;
    g.fix_body_len = 0;
}

/* Reads and checks the fix file again (the card can be changed by hand). */
static void fix_load(const char *tid) {
    fix_drop();
    if (!safir_fix_have_key()) return;
    char path[96];
    snprintf(path, sizeof(path), SAFIR_FIX_DIR "%s.fix", tid);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    long n = -1;
    if (fseek(f, 0, SEEK_END) == 0) n = ftell(f);
    if (n > 0 && n <= 256 * 1024 && fseek(f, 0, SEEK_SET) == 0 && (g.fix_buf = (char *)g.cfg.alloc((size_t)n))) {
        if (fread(g.fix_buf, 1, (size_t)n, f) != (size_t)n) fix_drop();
    }
    fclose(f);
    if (!g.fix_buf) return;
    SafirFixIter it;
    SafirFixEntry e;
    if (!safir_fix_verify(g.fix_buf, (size_t)n, kSafirFixPubKey, &g.fix_body, &g.fix_body_len) ||
        !safir_fix_begin(&it, g.fix_body, g.fix_body_len) || safir_fix_next(&it, &e) != 1 ||
        e.kind != SAFIR_FIX_TITLE || strcmp(e.title, tid) != 0) {
        fix_drop();
        snprintf(g.fix_note, sizeof(g.fix_note), "fix file failed its check (not used)");
    }
}

/* The fix's next entry of a kind (it: from safir_fix_begin). */
static bool fix_find(SafirFixIter *it, bool *started, SafirFixKind kind, SafirFixEntry *e) {
    if (!g.fix_body) return false;
    if (!*started) {
        if (!safir_fix_begin(it, g.fix_body, g.fix_body_len)) return false;
        *started = true;
    }
    int r;
    while ((r = safir_fix_next(it, e)) == 1)
        if (e->kind == kind) return true;
    return false;
}

/* ---- JS host ---- */
static char *js_load_file(void *user, const char *name, size_t *len) {
    (void)user;
    char path[256];
    if (strchr(name, '/') || strchr(name, '\\')) return NULL;
    /* Order: hooks/local/, signed file, hooks/ (0xDC00). */
    snprintf(path, sizeof(path), "%slocal/%s", g.cfg.dir, name);
    FILE *lf = fopen(path, "rb");
    if (lf) fclose(lf);
    if (!lf) {
        SafirFixIter it;
        SafirFixEntry e;
        bool started = false;
        while (fix_find(&it, &started, SAFIR_FIX_SCRIPT, &e)) {
            if (strcmp(e.name, name) != 0) continue;
            char *buf = (char *)g.cfg.alloc(e.len + SAFIR_JS_FILE_PAD + 1);
            if (!buf) return NULL;
            memcpy(buf, e.data, e.len);
            buf[e.len] = 0;
            *len = e.len;
            return buf;
        }
    }
    /* hooks/local/ first: the user's own or fixed scripts (the script build never touches it). */
    snprintf(path, sizeof(path), "%slocal/%s", g.cfg.dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(path, sizeof(path), "%s%s", g.cfg.dir, name);
        f = fopen(path, "rb");
    }
    if (!f) return NULL;
    char *buf = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long n = ftell(f);
        if (n > 0 && n < 512 * 1024 && fseek(f, 0, SEEK_SET) == 0 && (buf = (char *)g.cfg.alloc((size_t)n + SAFIR_JS_FILE_PAD + 1))) {
            size_t got = fread(buf, 1, (size_t)n, f);
            buf[got] = 0;
            *len = got;
        }
    }
    fclose(f);
    return buf;
}
static void js_free_file(void *user, const char *buf) {
    (void)user;
    g.cfg.release((void *)buf);
}
static void js_emit(void *user, const char *utf8, size_t len) {
    (void)user;
    mutexLock(&g.mx);
    if (g.text_title != g.hit_title) {
        safir_hook_text_reset(&g.text);
        g.text_title = g.hit_title;
    }
    const u64 now = now_ms();
    const bool grows = g.text.n && now - g.text.last_ms <= SAFIR_HOOK_JOIN_MS; /* as safir_hook_text_push joins */
    if (safir_hook_text_push(&g.text, utf8, len, now, SAFIR_HOOK_JOIN_MS))
        safir_history_add(&g.hist, g.hit_title, g.text.cps, g.text.n, grows ? SAFIR_HISTORY_GROWS : SAFIR_HISTORY_LINE);
    mutexUnlock(&g.mx);
}
static uint64_t js_now(void *user) {
    (void)user;
    return now_ms();
}

/* ---- the game ---- */
static bool game_version(u64 title, char *out, size_t cap) {
    out[0] = 0;
    /* NsApplicationControlData is 0x24000 bytes: the JS arena holds it before the engine opens. */
    if (g.cfg.arena_bytes < sizeof(NsApplicationControlData)) return false;
    bool ok = false;
    if (R_SUCCEEDED(smInitialize())) {
        if (R_SUCCEEDED(nsInitialize())) {
            u64 size = 0;
            NsApplicationControlData *d = (NsApplicationControlData *)g.cfg.arena;
            if (R_SUCCEEDED(nsGetApplicationControlData(NsApplicationControlSource_Storage, title, d, sizeof(*d), &size)) &&
                size >= sizeof(d->nacp)) {
                snprintf(out, cap, "%.*s", (int)sizeof(d->nacp.display_version), d->nacp.display_version);
                ok = out[0] != 0;
                /* its Japanese name (entry 2), else the first it has */
                const char *name = d->nacp.lang[2].name;
                for (int i = 0; i < 16 && !name[0]; ++i) name = d->nacp.lang[i].name;
                mutexLock(&g.mx);
                size_t n = strnlen(name, sizeof(d->nacp.lang[0].name));
                if (n >= sizeof(g.name)) /* cut before a character, not inside it */
                    for (n = sizeof(g.name) - 1; n && ((u8)name[n] & 0xC0) == 0x80; --n) {}
                memcpy(g.name, name, n);
                g.name[n] = 0;
                g.name_title = title;
                mutexUnlock(&g.mx);
            }
            nsExit();
        }
        smExit();
    }
    return ok;
}

/* The title's script from index.txt (tools/js/build_hook_scripts.js): the one for this game version
 * when there is one. *arena_kb: 0 when not set. */
static bool script_for(u64 title, const char *ver, char *out, size_t cap, unsigned *arena_kb) {
    *arena_kb = 0;
    { /* the fix's own script name first */
        SafirFixIter it;
        SafirFixEntry e;
        bool started = false;
        if (fix_find(&it, &started, SAFIR_FIX_INDEX, &e) && strlen(e.name) < cap) {
            memcpy(out, e.name, strlen(e.name) + 1);
            return true;
        }
    }
    char path[256], line[256], want[17];
    snprintf(path, sizeof(path), "%sindex.txt", g.cfg.dir);
    snprintf(want, sizeof(want), "%016llX", (unsigned long long)title);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    int found = 0;
    while (found < 2 && fgets(line, sizeof(line), f)) {
        const int r = safir_hook_index_line(line, want, ver, out, cap, arena_kb);
        if (r > found) found = r;
        else if (found && !r && strncmp(line, want, 16) != 0) break; /* a title's lines are together */
    }
    fclose(f);
    return found != 0;
}

/* The first module (rtld, or the main program when there is none): the scripts' 0x80000000. */
static u64 first_code_base(void) {
    u64 addr = 0;
    for (int guard = 0; guard < 4096; ++guard) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryDebugProcessMemory(&mi, &pi, g.dbg, addr))) return 0;
        if ((mi.type & 0xFF) == MemType_CodeStatic && (mi.perm & Perm_Rx) == Perm_Rx) return mi.addr;
        const u64 next = mi.addr + mi.size;
        if (next <= addr) return 0;
        addr = next;
    }
    return 0;
}

/* For the status line: where the code modules start, relative to the first one (the scripts
 * assume the main program at +0x4000, as in the emulators), e.g. "+0 +4000 +5c8000". */
static void code_layout(char *out, size_t cap) {
    out[0] = 0;
    u64 addr = 0, first = 0;
    size_t used = 0;
    int found = 0;
    for (int guard = 0; guard < 4096 && found < 4; ++guard) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryDebugProcessMemory(&mi, &pi, g.dbg, addr))) return;
        if ((mi.type & 0xFF) == MemType_CodeStatic && (mi.perm & Perm_Rx) == Perm_Rx) {
            if (!found) first = mi.addr;
            int n = snprintf(out + used, cap - used, "%s+%llx", found ? " " : "", (unsigned long long)(mi.addr - first));
            if (n < 0 || (size_t)n >= cap - used) return;
            used += (size_t)n;
            found++;
        }
        const u64 next = mi.addr + mi.size;
        if (next <= addr) return;
        addr = next;
    }
}

static bool is_code(u64 addr) {
    MemoryInfo mi;
    u32 pi;
    return R_SUCCEEDED(svcQueryDebugProcessMemory(&mi, &pi, g.dbg, addr)) && (mi.type & 0xFF) == MemType_CodeStatic &&
           (mi.perm & Perm_Rx) == Perm_Rx;
}

/* Every relocation for this title and version: the fix's lines, then hooks/relocs.txt. */
typedef void (*RelocFn)(const SafirHookReloc *r, void *ctx);
static void reloc_each(const char *tid, const char *ver, RelocFn fn, void *ctx) {
    SafirHookReloc r;
    SafirFixIter it;
    SafirFixEntry e;
    bool started = false;
    while (fix_find(&it, &started, SAFIR_FIX_RELOC, &e))
        if (safir_hook_reloc_parse(e.line, &r) && !strcmp(r.tid, tid) && !strcmp(r.ver, ver)) fn(&r, ctx);
    char path[256], line[160];
    snprintf(path, sizeof(path), "%srelocs.txt", g.cfg.dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f))
        if (safir_hook_reloc_parse(line, &r) && !strcmp(r.tid, tid) && !strcmp(r.ver, ver)) fn(&r, ctx);
    fclose(f);
}

typedef struct { char *from; size_t cap; bool found; } FromCtx;
static void from_fn(const SafirHookReloc *r, void *ctx) {
    FromCtx *c = (FromCtx *)ctx;
    if (!c->found) snprintf(c->from, c->cap, "%s", r->from);
    c->found = true;
}
/* The script version whose handlers this game version uses (false: no relocation). */
static bool reloc_from(const char *tid, const char *ver, char *from, size_t cap) {
    FromCtx c = { from, cap, false };
    reloc_each(tid, ver, from_fn, &c);
    return c.found;
}

static void move_fn(const SafirHookReloc *r, void *ctx) {
    uint64_t *moved = (uint64_t *)ctx;
    for (unsigned i = 0; i < g.js.nhooks; ++i)
        if (g.js.hook_emu[i] == r->old_emu && moved[i] == 0) moved[i] = r->new_emu;
}

/* Moves each hook to its address in this version; a hook with no line gets 0 (not armed).
 * Returns the hooks moved. */
static unsigned reloc_apply(const char *tid, const char *ver) {
    uint64_t moved[SAFIR_HOOK_MAX_BP];
    memset(moved, 0, sizeof(moved));
    reloc_each(tid, ver, move_fn, moved);
    unsigned n = 0;
    for (unsigned i = 0; i < g.js.nhooks; ++i) {
        g.js.hook_emu[i] = moved[i];
        if (moved[i]) n++;
    }
    return n;
}

static void js_shut(void) {
    if (g.js_open) safir_js_close(&g.js);
    g.js_open = false;
}

/* Handles one debug event. Returns false when the session must end (not ours, or exit). */
static bool handle_event(const DebugEventInfo *ev, bool *stopped) {
    if (ev->flags & DebugEventFlag_Stopped) *stopped = true;
    if (ev->type == DebugEventType_ExitProcess) {
        g.end_exc = 0;
        return false;
    }
    if (ev->type != DebugEventType_Exception) return true;
    const u32 exc = ev->info.exception.type;
    if (exc == DebugException_DebuggerAttached || exc == DebugException_DebuggerBreak) return true;
    /* The game only tells a debugger something: a module loaded (at its start), a C++ exception. */
    if (exc == DebugException_UserBreak &&
        (ev->info.exception.specific.user_break.break_reason & BreakReason_NotificationOnlyFlag))
        return true;
    g.end_exc = exc;
    int bp = -1;
    const SafirHookEvent e =
        safir_hook_engine_exception(&g.eng, ev->thread_id, exc, (u64)(uintptr_t)ev->info.exception.address, &bp);
    if (e == SAFIR_HOOK_EV_OTHER) {
        /* A second thread at a hook whose original is back already: it just runs on. */
        if (exc == DebugException_UndefinedInstruction)
            for (unsigned i = 0; i < g.eng.n; ++i)
                if (g.eng.bp[i].addr == (u64)(uintptr_t)ev->info.exception.address) return true;
        return false;
    }
    if (e == SAFIR_HOOK_EV_STEP) {
        ThreadContext ctx;
        memset(&ctx, 0, sizeof(ctx));
        svcSetDebugThreadContext(g.dbg, ev->thread_id, &ctx, SINGLE_STEP_CLEAR);
        return true;
    }
    /* A hit: the thread's registers go to the script's handler. */
    if (g.eng.bp[bp].rearm && g.rearm_at == 0) g.rearm_at = now_ms() + REARM_MS;
    const u64 since = g.eng.bp[bp].since;
    if (safir_hook_engine_busy(&g.eng, bp, now_ms())) {
#ifdef SAFIR_DEV
        FILE *o = fopen("sdmc:/switch/safir/find.log", "a");
        if (o) {
            fprintf(o, "hook %d: %u hits in %llu ms, rests %u ms\n", bp, SAFIR_HOOK_BUSY_HITS, (unsigned long long)(now_ms() - since), g.eng.bp[bp].rest_ms);
            fclose(o);
        }
#endif
        (void)since;
    }
    if (!g.js_open) return true;
    ThreadContext ctx;
    if (R_FAILED(svcGetDebugThreadContext(&ctx, g.dbg, ev->thread_id, RegisterGroup_CpuAll))) return true;
    uint64_t regs[SAFIR_JS_REGS];
    for (int i = 0; i < 29; ++i) regs[i] = ctx.cpu_gprs[i].x;
    regs[29] = ctx.fp;
    regs[30] = ctx.lr;
    regs[31] = ctx.sp;
    regs[32] = ctx.pc.x;
    if (safir_js_hit(&g.js, g.eng.bp[bp].id, regs) != 0) g.js_errors++;
    return true;
}

/* Reads every pending event. false: the session must end. */
static bool drain_events(void) {
    bool stopped = false, ok = true;
    DebugEventInfo ev;
    while (R_SUCCEEDED(svcGetDebugEvent(&ev, g.dbg)))
        if (!handle_event(&ev, &stopped)) ok = false;
    if (ok && stopped) svcContinueDebugEvent(g.dbg, CONTINUE_FLAGS, NULL, 0);
    return ok;
}

static void detach(const char *why) {
    mutexLock(&g.mx);
    g.attached = g.is_found = false;
    g.session_gen++;
    g.text_title = 0;
    safir_hook_text_reset(&g.text);
    mutexUnlock(&g.mx);
    if (g.dbg != INVALID_HANDLE) {
        /* Threads stepping over an instruction finish their step first; then every original
         * instruction goes back while the game is stopped. */
        for (int i = 0; i < 10 && safir_hook_engine_pending_steps(&g.eng) > 0; ++i) {
            if (R_FAILED(svcWaitSynchronizationSingle(g.dbg, 20000000ULL))) break;
            if (!drain_events()) break;
        }
        svcBreakDebugProcess(g.dbg);
        DebugEventInfo ev;
        while (R_SUCCEEDED(svcGetDebugEvent(&ev, g.dbg))) {
            if (ev.type == DebugEventType_Exception && ev.info.exception.type == DebugException_BreakPoint) {
                ThreadContext ctx; /* a step that ended meanwhile */
                memset(&ctx, 0, sizeof(ctx));
                svcSetDebugThreadContext(g.dbg, ev.thread_id, &ctx, SINGLE_STEP_CLEAR);
            }
        }
        safir_hook_engine_restore_all(&g.eng);
        svcCloseHandle(g.dbg); /* the game runs on */
        g.dbg = INVALID_HANDLE;
    }
    js_shut();
    g.npaths = 0;
    g.base = 0;
    g.rearm_at = 0;
    if (why) set_status("%s", why);
}

/* Attaches as a debugger. The game stays stopped until the caller continues it. */
static bool open_game(u64 pid) {
    if (R_FAILED(svcDebugActiveProcess(&g.dbg, pid))) {
        g.dbg = INVALID_HANDLE;
        set_status("Text hooks: cannot attach (cheats on?)");
        js_shut();
        return false;
    }
    SafirHookOps ops = { NULL, proc_read, proc_write, proc_step };
    safir_hook_engine_init(&g.eng, &ops);
    bool is64 = true;
    DebugEventInfo ev;
    while (R_SUCCEEDED(svcGetDebugEvent(&ev, g.dbg)))
        if (ev.type == DebugEventType_CreateProcess) is64 = (ev.info.create_process.flags & 1) != 0;
    g.base = is64 ? first_code_base() : 0;
    if (!is64 || g.base == 0) {
        detach(is64 ? "Text hooks: no code module" : "Text hooks: 32-bit games are not supported");
        return false;
    }
    return true;
}

/* From here on the hooked text is this game's. */
static void session_begin(u64 pid, u64 title) {
    g.pid = pid;
    g.title = title;
    g.hit_title = title;
    g.js_errors = 0;
    mutexLock(&g.mx);
    g.attached = true;
    g.session_gen++;
    g.text_title = title;
    g.is_found = g.npaths > 0;
    g.temporary = g.resting = false;
    for (unsigned i = 0; i < g.npaths; ++i) g.temporary |= g.paths[i].heap != 0;
    safir_hook_text_reset(&g.text);
    mutexUnlock(&g.mx);
}

/* ---- found hooks: places in the game's memory that hold the line (safir_hook_find.h) ---- */
#define FOUND_FILE "%slocal/found.txt"

static int find_read(void *user, uint64_t addr, void *dst, size_t n) {
    (void)user;
    return R_SUCCEEDED(svcReadDebugProcessMemory(dst, g.dbg, addr, n)) ? 0 : -1;
}
static bool find_region(void *user, uint64_t *cursor, SafirFindRegion *out) {
    (void)user;
    for (int guard = 0; guard < 65536; ++guard) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryDebugProcessMemory(&mi, &pi, g.dbg, *cursor))) return false;
        const u64 next = mi.addr + mi.size;
        if (next <= *cursor) return false;
        *cursor = next;
        const u32 type = mi.type & 0xFF;
        if ((mi.perm & Perm_Rw) != Perm_Rw || (type != MemType_Heap && type != MemType_CodeMutable && type != MemType_ModuleCodeMutable))
            continue;
        if (mi.attr & MemAttr_IsUncached) continue; /* pictures for the GPU */
        out->addr = mi.addr;
        out->size = mi.size;
        out->fixed = type == MemType_CodeMutable;
        return true;
    }
    return false;
}
static const SafirFindOps kFindOps = { NULL, find_read, find_region, NULL };

static u64 heap_base(void) {
    u64 addr = 0;
    for (int guard = 0; guard < 65536; ++guard) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryDebugProcessMemory(&mi, &pi, g.dbg, addr))) return 0;
        if ((mi.type & 0xFF) == MemType_Heap) return mi.addr;
        if (mi.addr + mi.size <= addr) return 0;
        addr = mi.addr + mi.size;
    }
    return 0;
}

/* The version as one word, for the file. */
static const char *found_ver(void) {
    static char v[sizeof(g.ver)];
    snprintf(v, sizeof(v), "%s", g.ver[0] ? g.ver : "?");
    for (char *c = v; *c; ++c)
        if (*c <= ' ') *c = '_';
    return v;
}

/* "<title id> <version> again": a hook was found but is good only until the game closes. */
static bool found_again_line(const char *line) {
    char mine[64];
    snprintf(mine, sizeof(mine), "%s %s again", g.tid, found_ver());
    return strncmp(line, mine, strlen(mine)) == 0;
}

/* hooks/local/found.txt: this game version's lines. Proven paths are used at once; the others become
 * the seeds of f, or are only noted (f NULL). */
static void found_load(SafirFind *f) {
    g.npaths = 0;
    g.again = g.unproven = false;
    char path[256], line[160], tid[17], ver[24];
    snprintf(path, sizeof(path), FOUND_FILE, g.cfg.dir);
    FILE *in = fopen(path, "r");
    if (!in) return;
    SafirTextPath p;
    while (fgets(line, sizeof(line), in)) {
        g.again |= found_again_line(line);
        if (!safir_text_path_parse(line, tid, ver, &p) || strcmp(tid, g.tid) || strcmp(ver, found_ver())) continue;
        if (p.proven && g.npaths < MAX_PATHS) g.paths[g.npaths++] = p;
        if (!p.proven) g.unproven |= !f || safir_find_seed(f, &p);
    }
    fclose(in);
}

/* Writes the file again with these paths as this version's lines (none: they are removed), or with the
 * note to search at each start: a place in the heap is another one then. */
static bool found_save(const SafirTextPath *paths, unsigned npaths, bool again) {
    char path[256], tmp[256], line[160], tid[17], ver[24];
    snprintf(path, sizeof(path), "%slocal", g.cfg.dir);
    mkdir(path, 0777);
    snprintf(path, sizeof(path), FOUND_FILE, g.cfg.dir);
    snprintf(tmp, sizeof(tmp), FOUND_FILE ".new", g.cfg.dir);
    FILE *out = fopen(tmp, "w");
    if (!out) return false;
    bool ok = true;
    FILE *in = fopen(path, "r");
    if (!in) ok = fputs("# Text hooks Safir found: title id, game version, encoding, place\n", out) >= 0;
    SafirTextPath p;
    while (in && fgets(line, sizeof(line), in))
        if ((!safir_text_path_parse(line, tid, ver, &p) || strcmp(tid, g.tid) || strcmp(ver, found_ver())) && !found_again_line(line))
            ok &= fputs(line, out) >= 0;
    if (in) fclose(in);
    if (again) ok &= fprintf(out, "%s %s again\n", g.tid, found_ver()) > 0;
    for (unsigned i = 0; i < npaths && !again; ++i)
        ok &= safir_text_path_format(g.tid, found_ver(), &paths[i], line, sizeof(line)) > 0 && fprintf(out, "%s\n", line) > 0;
    ok &= fclose(out) == 0;
    if (!ok) {
        remove(tmp);
        return false;
    }
    remove(path);
    return rename(tmp, path) == 0;
}

/* A found hook: the text is passed on when it stopped changing (games that type it out). */
static void poll_paths(void) {
    static char text[SAFIR_HOOK_TEXT_MAX * 3];
    uint32_t cps[256];
    size_t len = 0;
    bool japanese = false;
    u32 hash = 2166136261u;
    for (unsigned i = 0; i < g.npaths; ++i) {
        uint64_t a;
        if (!safir_text_path_resolve(&kFindOps, &g.paths[i], g.base, g.heap, &a)) continue;
        const size_t n = safir_text_path_clean(cps, safir_text_path_read(&kFindOps, a, (SafirTextEnc)g.paths[i].enc, cps, 256));
        japanese |= safir_hook_is_japanese(cps, n) != 0;
        if (len && n) text[len++] = '\n';
        for (size_t k = 0; k < n && len + 6 < sizeof(text); ++k) {
            len += safir_utf8_encode(cps[k], text + len);
            hash = (hash ^ cps[k]) * 16777619u;
        }
    }
    const bool still = hash == g.poll_hash;
    g.poll_hash = hash;
    if (!japanese || !still || hash == g.taken_hash) return;
    g.taken_hash = hash;
    mutexLock(&g.mx);
    g.text.n = 0; /* the whole line every time: it replaces the last one */
    if (safir_hook_text_push(&g.text, text, len, now_ms(), 0))
        safir_history_add(&g.hist, g.text_title, g.text.cps, g.text.n, SAFIR_HISTORY_LINE);
    mutexUnlock(&g.mx);
}

static bool attach_paths(u64 pid, u64 title) {
    if (!open_game(pid)) return false;
    g.heap = heap_base();
    svcContinueDebugEvent(g.dbg, CONTINUE_FLAGS, NULL, 0);
    g.poll_hash = g.taken_hash = 0;
    session_begin(pid, title);
    set_status("Text hooks on: found by Safir for %s", g.ver[0] ? g.ver : "this game");
    return true;
}

/* ---- the search ---- */
static bool find_wanted(void) {
    mutexLock(&g.mx);
    const bool on = g.find_on;
    mutexUnlock(&g.mx);
    return on && !g.quit;
}

static bool s_find_lost; /* the game ended or crashed meanwhile */
static bool find_going(void *user, unsigned percent) {
    (void)user;
    /* The game stops at every debug event (a new thread is one) until it is taken. */
    if (R_SUCCEEDED(svcWaitSynchronizationSingle(g.dbg, 0)) && !drain_events()) {
        s_find_lost = true;
        return false;
    }
    set_status("Hook search: %u%%. Keep this line on the screen", percent);
    return find_wanted();
}

#ifdef SAFIR_DEV
static void find_log(const SafirFind *f, SafirFindState st, u64 ms) {
    FILE *o = fopen("sdmc:/switch/safir/find.log", "a");
    if (!o) return;
    fprintf(o, "state %d after %llu ms: %llu KB a pass, %u hits, %u copies, %u nodes, %u paths, module %llx heap %llx\n", (int)st,
            (unsigned long long)ms, (unsigned long long)(f->searched / 1024), f->nhit, f->copies, f->nnode, f->npath,
            (unsigned long long)f->module, (unsigned long long)f->heap);
    for (unsigned i = 0; i < f->nnode && f->node[i].level == 0; ++i)
        fprintf(o, "  copy %llx enc %u\n", (unsigned long long)f->node[i].addr, f->node[i].enc);
    for (unsigned i = 0; i < f->npath; ++i) {
        char line[160];
        if (safir_text_path_format(g.tid, found_ver(), &f->path[i].p, line, sizeof(line)) > 0)
            fprintf(o, "  path %s rank %x cover %llx\n", line + 17, (unsigned)f->path[i].rank, (unsigned long long)f->path[i].cover);
    }
    for (unsigned i = 0; i < f->nfound; ++i) fprintf(o, "  found %u: %c+%llx ...\n", i, f->found[i].heap ? 'h' : 'm', (unsigned long long)f->found[i].off[0]);
    fclose(o);
}
#endif

_Static_assert(sizeof(SafirFind) <= SAFIR_JS_ARENA_BYTES, "the search works in the script arena");
/* One search, from the attach to the saved hook. The script's arena is the work space. */
static void find_session(void) {
    u64 pid = 0, title = 0;
    if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || pid == 0 || R_FAILED(pminfoGetProgramId(&title, pid))) {
        set_status("Hook search: start a game first");
        svcSleepThread(500000000ULL);
        return;
    }
    snprintf(g.tid, sizeof(g.tid), "%016llX", (unsigned long long)title);
    if (!game_version(title, g.ver, sizeof(g.ver))) g.ver[0] = 0;
    if (!open_game(pid)) {
        g.by_itself = false;
        text_hook_find(false);
        return;
    }
    const u64 heap = heap_base();
    svcContinueDebugEvent(g.dbg, CONTINUE_FLAGS, NULL, 0);
    SafirFind *f = (SafirFind *)g.cfg.arena;
    SafirFindOps ops = kFindOps;
    ops.going = find_going;
    safir_find_begin(f, &ops, g.base, heap);
    const bool by_itself = g.by_itself;
    g.by_itself = false;
    if (by_itself) found_load(f); /* the paths of the last start: first they are checked */
    set_status(f->nseed ? "Text hook of the last start: open Safir on a line of dialogue, to check it"
                        : "Hook search: open Safir on a line of dialogue");
    s_find_lost = false;
    u32 seen = 0; /* the line may have come before the game was open */
    bool found = false;
    u64 next_check = now_ms() + 1000;
    while (!found && !s_find_lost && find_wanted()) {
        if (R_SUCCEEDED(svcWaitSynchronizationSingle(g.dbg, 50000000ULL)) && !drain_events()) s_find_lost = true;
        if (now_ms() >= next_check) {
            next_check = now_ms() + 1000;
            u64 now = 0;
            if (R_FAILED(pmdmntGetApplicationProcessId(&now)) || now != pid) s_find_lost = true;
        }
        uint32_t line[SAFIR_FIND_LINE];
        mutexLock(&g.mx);
        const bool fresh = g.find_seq != seen;
        const unsigned n = g.find_n;
        seen = g.find_seq;
        memcpy(line, g.find_cps, sizeof(line));
        mutexUnlock(&g.mx);
        if (!fresh || s_find_lost) continue;
        /* Seconds of work: only the time the game leaves over, on any core. */
        s32 core = -1;
        u64 mask = 0;
        const bool moved = R_SUCCEEDED(svcGetThreadCoreMask(&core, &mask, CUR_THREAD_HANDLE)) &&
                           R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, 0x7));
        svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3B);
        const u64 t0 = now_ms();
        SafirFindState st = safir_find_line(f, line, n);
        if (st == SAFIR_FIND_NO_PATH && f->nseed) { /* good for one start only: from now on a search at each */
            safir_find_unseed(f);
            found_save(NULL, 0, true);
            st = safir_find_line(f, line, n);
        }
        svcSetThreadPriority(CUR_THREAD_HANDLE, HOOK_PRIO);
        if (moved) svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, mask);
#ifdef SAFIR_DEV
        find_log(f, st, now_ms() - t0);
#endif
        (void)t0;
        switch (st) {
        case SAFIR_FIND_SHORT: set_status("Hook search: this line is too short. Show a longer one"); break;
        case SAFIR_FIND_SAME: break;
        case SAFIR_FIND_NO_TEXT: set_status("Hook search: this line is not in the game's memory. Try the next line"); break;
        case SAFIR_FIND_NO_PATH: set_status("Hook search: no fixed place leads to this line. Try the next line"); break;
        case SAFIR_FIND_NEXT_LINE:
            if (f->nseed) set_status("Text hook of the last start: checking (%u of %u). Scan the next line", f->checks, SAFIR_FIND_SEED_LINES);
            else set_status("Hook search: good. Show the next line and scan it (%u of %u)", f->checks + 1, SAFIR_FIND_CHECKS);
            break;
        case SAFIR_FIND_FOUND: found = true; break;
        case SAFIR_FIND_STOPPED: break;
        }
    }
    if (found) {
        g.npaths = f->nfound;
        memcpy(g.paths, f->found, sizeof(g.paths));
        const bool proven = g.paths[0].proven != 0;
        SafirTextPath keep[SAFIR_FIND_SEEDS];
        /* A search that started by itself: this game's paths failed at a new start before. */
        const unsigned nkeep = proven || !by_itself ? safir_find_keep(f, keep, proven ? g.npaths : SAFIR_FIND_SEEDS) : 0;
        const bool saved = found_save(keep, nkeep, nkeep == 0);
        g.heap = heap;
        g.poll_hash = g.taken_hash = 0;
        session_begin(pid, title);
        set_status("Text hook %s", !saved  ? "found, but found.txt could not be written"
                                   : proven ? "found and saved: it works after a new start too"
                                   : nkeep  ? "found. Safir checks it at the game's next start"
                                            : "found. This game needs a search at each start: Safir does it while you scan");
        mutexLock(&g.mx);
        g.find_on = false;
        mutexUnlock(&g.mx);
        return;
    }
    detach(s_find_lost ? "Hook search: the game closed" : "Hook search stopped");
    text_hook_find(false);
}

/* Prepare and attach to the running game. */
static bool attach_inner(u64 pid, u64 title, const char *tid, char *ver) {
    char script[200];
    const bool have_ver = ver[0] != 0;
    unsigned arena_kb = 0;
    if (!script_for(title, ver, script, sizeof(script), &arena_kb)) {
        set_status("No text hooks for %s", tid);
        return false;
    }
    if (arena_kb * 1024u > g.cfg.arena_bytes) {
        set_status("Text hooks: this game's script needs %u KB of script memory (%u KB here)", arena_kb,
                   (unsigned)(g.cfg.arena_bytes / 1024));
        return false;
    }

    SafirJsHost h;
    memset(&h, 0, sizeof(h));
    h.read = proc_read;
    h.load_file = js_load_file;
    h.free_file = js_free_file;
    h.emit = js_emit;
    h.now_ms = js_now;
    if (safir_js_open(&g.js, g.cfg.arena, g.cfg.arena_bytes, &h) != 0) {
        set_status("Text hooks: no memory for scripts");
        return false;
    }
    g.js_open = true;
    int n = safir_js_load_game(&g.js, "_prelude.js", script, have_ver ? ver : NULL, tid);
    if (n < 0) {
        set_status("Hook script error: %.60s", g.js.err);
        js_shut();
        return false;
    }
    bool other_ver = false;
    char from[24] = "";
    if (n == 0 && have_ver && reloc_from(tid, ver, from, sizeof(from))) { /* a moved hook: relocs.txt */
        js_shut();
        if (safir_js_open(&g.js, g.cfg.arena, g.cfg.arena_bytes, &h) != 0) {
            set_status("Text hooks: no memory for scripts");
            return false;
        }
        g.js_open = true;
        n = safir_js_load_game(&g.js, "_prelude.js", script, from, tid);
        if (n < 0) {
            set_status("Hook script error: %.60s", g.js.err);
            js_shut();
            return false;
        }
        if (n > 0 && reloc_apply(tid, ver) == 0) n = 0;
        if (n == 0) from[0] = 0;
    }
    if (n == 0 && have_ver && g.cfg.any_version) { /* the script's default version, on request */
        js_shut();
        if (safir_js_open(&g.js, g.cfg.arena, g.cfg.arena_bytes, &h) != 0) {
            set_status("Text hooks: no memory for scripts");
            return false;
        }
        g.js_open = true;
        n = safir_js_load_game(&g.js, "_prelude.js", script, NULL, tid);
        if (n < 0) {
            set_status("Hook script error: %.60s", g.js.err);
            js_shut();
            return false;
        }
        other_ver = n > 0;
    }
    if (n == 0) {
        set_status("No text hooks for version %s (text_hook_any_version=1 tries the script's own)",
                   have_ver ? ver : "?");
        js_shut();
        return false;
    }

    if (!open_game(pid)) return false;
    char layout[48];
    code_layout(layout, sizeof(layout));
    u32 insn0 = 0; /* the first hook's original instruction, for the status line */
    unsigned armed = 0;
    for (unsigned i = 0; i < g.js.nhooks; ++i) {
        if (g.js.hook_emu[i] == 0) continue; /* relocs.txt has no address for it in this version */
        const u64 a = safir_hook_map_addr(g.js.hook_emu[i], g.base);
        if (i == 0 && is_code(a)) svcReadDebugProcessMemory(&insn0, g.dbg, a, sizeof(insn0));
        if (is_code(a) && safir_hook_engine_add(&g.eng, a, i) == 0) armed++;
    }
    svcContinueDebugEvent(g.dbg, CONTINUE_FLAGS, NULL, 0);
    if (armed == 0) {
        detach("Text hooks: addresses not in the game's code");
        return false;
    }
    session_begin(pid, title);
    set_status("Text hooks on: %u of %u (%s%s%s); code %s; insn %08x%s%s", armed, g.js.nhooks,
               have_ver ? ver : "version ?", other_ver ? ", script's own version" : from[0] ? ", moved from " : "",
               other_ver ? "" : from, layout, (unsigned)insn0, g.fix_note[0] ? "; " : "", g.fix_note);
    return true;
}

static bool attach(u64 pid, u64 title) {
    snprintf(g.tid, sizeof(g.tid), "%016llX", (unsigned long long)title);
    if (!game_version(title, g.ver, sizeof(g.ver))) g.ver[0] = 0;
    found_load(NULL);
    if (g.npaths) return attach_paths(pid, title);
    if ((g.again || g.unproven) && g.again_pid != pid) { /* once for each start of the game */
        g.again_pid = pid;
        g.by_itself = true;
        text_hook_find(true);
        return false;
    }
    g.fix_note[0] = 0;
    fix_load(g.tid);
    const bool ok = attach_inner(pid, title, g.tid, g.ver);
    fix_drop(); /* the script and the relocations are loaded */
    if (!ok) {
        if (g.fix_note[0]) {
            char st[sizeof(g.status)];
            snprintf(st, sizeof(st), "%s", g.status);
            set_status("%.200s; %s", st, g.fix_note);
        }
    }
    return ok;
}

static void hook_thread(void *arg) {
    (void)arg;
    g.dbg = INVALID_HANDLE;
    u64 next_check = 0, last_tick = 0;
    while (!g.quit) {
        mutexLock(&g.mx);
        const bool find = g.find_on, forget = g.forget;
        g.forget = false;
        mutexUnlock(&g.mx);
        if (forget && (g.npaths || g.again || g.unproven)) {
            g.npaths = 0;
            g.again = g.unproven = false;
            found_save(NULL, 0, false);
            detach("Text hooks: found hook removed");
        }
        if (find) {
            detach(NULL);
            find_session();
            g.failed_pid = 0;
            continue;
        }
        if (g.dbg == INVALID_HANDLE) {
            u64 pid = 0, title = 0;
            if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || pid == 0) {
                g.failed_pid = 0;
                set_status("Text hooks: no game running");
                svcSleepThread(1000000000ULL);
                continue;
            }
            if (pid == g.failed_pid || R_FAILED(pminfoGetProgramId(&title, pid))) {
                svcSleepThread(1000000000ULL);
                continue;
            }
            if (!attach(pid, title)) g.failed_pid = pid;
            next_check = now_ms() + 1000;
            continue;
        }
        const Result rc = svcWaitSynchronizationSingle(g.dbg, 50000000ULL);
        if (R_SUCCEEDED(rc) && !drain_events()) {
            char why[48];
            snprintf(why, sizeof(why), g.end_exc ? "Text hooks off (exception %u in the game)" : "Text hooks: game closed", (unsigned)g.end_exc);
            detach(why);
            g.failed_pid = g.pid;
            continue;
        }
        const u64 t = now_ms();
        const bool resting = safir_hook_engine_wake(&g.eng, t);
        if (resting != g.resting) {
            mutexLock(&g.mx);
            g.resting = resting;
            mutexUnlock(&g.mx);
        }
        if (g.rearm_at && t >= g.rearm_at) {
            g.rearm_at = 0;
            safir_hook_engine_rearm(&g.eng);
        }
        if (t - last_tick >= 50) {
            last_tick = t;
            if (g.npaths) poll_paths();
            else safir_js_tick(&g.js);
        }
        if (t >= next_check) { /* the game quit or another one runs */
            next_check = t + 1000;
            u64 pid = 0;
            if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || pid != g.pid) detach("Text hooks: game closed");
        }
    }
    detach(NULL);
}

int text_hook_start(const TextHookCfg *cfg) {
    if (g.started) return 0;
    memset(&g, 0, sizeof(g));
    g.cfg = *cfg;
    g.dbg = INVALID_HANDLE;
    mutexInit(&g.mx);
    safir_hook_text_reset(&g.text);
    snprintf(g.status, sizeof(g.status), "Text hooks: starting");
    g.status_gen = 1;
    /* Above the game's threads so a stopped game waits as short as possible. */
    Result rc = threadCreate(&g.thread, hook_thread, NULL, NULL, STACK_BYTES, HOOK_PRIO, -2);
    if (R_SUCCEEDED(rc)) rc = threadStart(&g.thread);
    if (R_FAILED(rc)) {
        threadClose(&g.thread);
        return -1;
    }
    g.started = true;
    return 0;
}

void text_hook_stop(void) {
    if (!g.started) return;
    g.quit = true;
    /* A search runs only when the game leaves time: not while this waits for it. */
    do svcSetThreadPriority(g.thread.handle, HOOK_PRIO);
    while (R_FAILED(svcWaitSynchronizationSingle(g.thread.handle, 100000000ULL)));
    threadWaitForExit(&g.thread);
    threadClose(&g.thread);
    g.started = false;
}

size_t text_hook_snapshot_meta(uint32_t *cps, size_t cap, TextHookMeta *meta) {
    if (!g.started) {
        if (meta) memset(meta, 0, sizeof(*meta));
        return 0;
    }
    mutexLock(&g.mx);
    const size_t n = (cps && cap > 0) ? (g.text.n < cap ? g.text.n : cap) : 0;
    if (n > 0) memcpy(cps, g.text.cps, n * sizeof(uint32_t));
    if (meta) {
        meta->title = g.text_title;
        meta->last_ms = g.text.last_ms;
        meta->now_ms = now_ms();
        meta->seq = g.text.seq;
        meta->session_gen = g.session_gen;
        meta->attached = g.attached ? 1 : 0;
        meta->maybe_old = g.attached && g.temporary;
        meta->resting = g.attached && g.resting;
    }
    mutexUnlock(&g.mx);
    return n;
}

size_t text_hook_snapshot(uint32_t *cps, size_t cap, uint64_t *title, uint32_t *seq) {
    TextHookMeta meta;
    const size_t n = text_hook_snapshot_meta(cps, cap, &meta);
    if (title) *title = meta.title;
    if (seq) *seq = meta.seq;
    return n;
}

void text_hook_history_seen(uint64_t title, const uint32_t *cps, size_t n) {
    mutexLock(&g.mx);
    if (!g.attached || g.text_title != title || g.text.n == 0) safir_history_add(&g.hist, title, cps, n, SAFIR_HISTORY_SEEN);
    mutexUnlock(&g.mx);
}

bool text_hook_history(uint64_t title, uint32_t *first, uint32_t *end) {
    mutexLock(&g.mx);
    const bool any = g.hist.title == title && g.hist.count > 0;
    *end = g.hist.end;
    *first = g.hist.end - g.hist.count;
    mutexUnlock(&g.mx);
    return any;
}

size_t text_hook_history_line(uint32_t id, uint32_t *cps, size_t cap) {
    mutexLock(&g.mx);
    const size_t n = safir_history_get(&g.hist, id, cps, cap);
    mutexUnlock(&g.mx);
    return n;
}

void text_hook_find(bool on) {
    if (!g.started) return;
    mutexLock(&g.mx);
    g.find_on = on;
    if (on) g.find_seq = 0;
    mutexUnlock(&g.mx);
}

bool text_hook_finding(void) {
    if (!g.started) return false;
    mutexLock(&g.mx);
    const bool on = g.find_on;
    mutexUnlock(&g.mx);
    return on;
}

void text_hook_find_line(const uint32_t *cps, size_t n) {
    if (!g.started) return;
    if (n > SAFIR_FIND_LINE) n = SAFIR_FIND_LINE;
    mutexLock(&g.mx);
    memcpy(g.find_cps, cps, n * sizeof(cps[0]));
    g.find_n = (unsigned)n;
    g.find_seq++;
    mutexUnlock(&g.mx);
}

bool text_hook_is_found(void) {
    if (!g.started) return false;
    mutexLock(&g.mx);
    const bool yes = g.is_found;
    mutexUnlock(&g.mx);
    return yes;
}

void text_hook_forget(void) {
    if (!g.started) return;
    mutexLock(&g.mx);
    g.forget = true;
    mutexUnlock(&g.mx);
}

bool text_hook_game_name(uint64_t title, char *out, size_t cap) {
    if (!g.started) return false;
    mutexLock(&g.mx);
    const bool ok = g.name_title == title && g.name[0] != 0 && strlen(g.name) < cap;
    if (ok) snprintf(out, cap, "%s", g.name);
    mutexUnlock(&g.mx);
    return ok;
}

void text_hook_status(char *buf, size_t cap, uint32_t *gen) {
    if (!g.started) {
        snprintf(buf, cap, "Text hooks off");
        if (gen) *gen = 0;
        return;
    }
    mutexLock(&g.mx);
    if (g.js_errors) snprintf(buf, cap, "%s (script errors %u)", g.status, g.js_errors);
    else snprintf(buf, cap, "%s", g.status);
    if (gen) *gen = g.status_gen + g.js_errors;
    mutexUnlock(&g.mx);
}
