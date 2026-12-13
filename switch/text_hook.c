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

#include "fix_net.h"
#include "safir_fix.h"
#include "safir_fix_pubkey.h"
#include "safir_hook.h"
#include "safir_js.h"
#include "text_hook.h"

#define CONTINUE_FLAGS (1u | 2u | 4u) /* ExceptionHandled | EnableExceptionEvent | ContinueAll */
#define SINGLE_STEP_SET (1u << 30)
#define SINGLE_STEP_CLEAR (1u << 31)
#define REARM_MS 40u /* no single step: the break goes back in after this */
#define STACK_BYTES (64u * 1024u)

typedef struct {
    TextHookCfg cfg;
    Thread thread;
    bool started;
    volatile bool quit;

    Mutex mx; /* guards text, text_title, attached, session_gen, status, status_gen */
    SafirHookText text;
    u64 text_title;
    u32 session_gen;
    bool attached;
    char status[320];
    u32 status_gen;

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
    unsigned hits, sent, kept; /* for the status line: breakpoint hits, texts the scripts sent, texts kept */
    u8 raw[2][16];             /* the last two hits: first bytes at x0 (status line, finding encodings) */
    char last_sent[2][25];     /* the start of the last two texts the scripts sent */
    volatile bool rehook;      /* cmd file: detach and attach again (new scripts, relocs.txt) */
    volatile bool reload;      /* cmd file: the UI reads config.ini again (text_hook_take_reload) */
    volatile bool shot;        /* cmd file: the UI saves its framebuffer (text_hook_take_shot) */
    volatile bool state;       /* cmd file: write state.txt (text_hook_take_state) */
    volatile bool hide;        /* cmd file: hide the overlay (text_hook_take_hide) */
    volatile uint64_t key_mask;/* cmd file: pending HidNpadButton_* mask (text_hook_take_key) */
    u64 next_cmd;              /* when to look for the cmd file again */
    u64 awake_until, next_report;
    Result idle_rc;
    unsigned idle_reports;

    /* Fix server (fix_net.h), both opt-in and changeable while running (Settings). */
    volatile bool fix_download, fix_report;
    char *fix_buf;             /* the title's verified fix file, only while attach() loads the script */
    const char *fix_body;
    size_t fix_body_len;
    char fix_note[96];         /* the last fix server result, for the status line */
    char report[1024];         /* a report waiting for the game to close (never sent while attached) */
    u64 reported_pid;          /* one report per game run */
    char ver[24];              /* the attached game's version */
} TextHookState;

static TextHookState g;

static u64 now_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000ULL; }

/* sdmc:/switch/safir/hooks.log: every status change, also while the overlay is hidden (the UI's
 * events.log only sees what it shows). Only this thread writes it, so it needs no lock. The
 * last load's lines become hooks.prev.log; at 300 lines the file starts again. */
static void hook_log(const char *line) {
    static unsigned lines = 0;
    static bool started = false;
    static u64 t0 = 0;
    if (!started) {
        remove("sdmc:/switch/safir/hooks.prev.log");
        rename("sdmc:/switch/safir/hooks.log", "sdmc:/switch/safir/hooks.prev.log");
        t0 = now_ms();
    }
    FILE *f = fopen("sdmc:/switch/safir/hooks.log", (!started || lines >= 300) ? "w" : "a");
    if (!f) return;
    if (lines >= 300) lines = 0;
    started = true;
    fprintf(f, "%8llu ms  %s\n", (unsigned long long)(now_ms() - t0), line);
    fclose(f);
    lines++;
}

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
    if (changed) hook_log(b);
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

/* ---- the title's fix from the fix server (sdmc:/config/safir/fixes/<tid>.fix) ---- */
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
    /* Order: hooks/local/ (by hand), the fix server's fix, hooks/ (0xDC00). */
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
    g.sent++;
    memcpy(g.last_sent[0], g.last_sent[1], sizeof(g.last_sent[1]));
    snprintf(g.last_sent[1], sizeof(g.last_sent[1]), "%.*s",
             (int)(len < sizeof(g.last_sent[1]) - 1 ? len : sizeof(g.last_sent[1]) - 1), utf8);
    if (safir_hook_text_push(&g.text, utf8, len, now_ms(), SAFIR_HOOK_JOIN_MS)) g.kept++;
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
            }
            nsExit();
        }
        smExit();
    }
    return ok;
}

/* index.txt: "<title id> <script>[ arena=<KB>]"; arena= marks a script that needs more script
 * memory than SAFIR_JS_ARENA_BYTES (tools/js/build_hook_scripts.js). *arena_kb: 0 when not set. */
static bool script_for(u64 title, char *out, size_t cap, unsigned *arena_kb) {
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
    bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || strncmp(line, want, 16) != 0 || line[16] != ' ') continue;
        size_t n = strcspn(line + 17, " \r\n");
        if (n == 0 || n >= cap) continue;
        memcpy(out, line + 17, n);
        out[n] = 0;
        const char *a = strstr(line + 17 + n, " arena=");
        if (a) *arena_kb = (unsigned)strtoul(a + 7, NULL, 10);
        found = true;
    }
    fclose(f);
    return found;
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

/* Research aid, opt-in: when the folder sdmc:/config/safir/dump/ exists, the main program's code
 * and read-only data (from the second code module up to the next one) go to
 * <tid>_<version>.bin once per version, with the regions in <tid>_<version>.txt. Used to find
 * where a hook moved after a game update. The game is stopped while it writes; the script arena
 * is the buffer (nothing else uses it yet). */
static void dump_code(u64 pid, const char *tid, const char *ver) {
    char bin[160], txt[160];
    snprintf(bin, sizeof(bin), "sdmc:/config/safir/dump/%s_%s.bin", tid, ver);
    snprintf(txt, sizeof(txt), "sdmc:/config/safir/dump/%s_%s.txt", tid, ver);
    FILE *f = fopen(txt, "rb");
    if (f) { fclose(f); return; } /* done for this version */
    FILE *t = fopen(txt, "w");
    if (!t) return; /* no dump folder: off */
    FILE *b = fopen(bin, "wb");
    if (!b) { fclose(t); return; }
    Handle h;
    if (R_FAILED(svcDebugActiveProcess(&h, pid))) {
        fprintf(t, "attach failed\n");
        fclose(b);
        fclose(t);
        return;
    }
    DebugEventInfo ev;
    while (R_SUCCEEDED(svcGetDebugEvent(&ev, h))) {}
    u64 addr = 0, first = 0, total = 0;
    int rx = 0;
    for (int guard = 0; guard < 4096; ++guard) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryDebugProcessMemory(&mi, &pi, h, addr))) break;
        const bool code = (mi.type & 0xFF) == MemType_CodeStatic;
        const bool isrx = code && (mi.perm & Perm_Rx) == Perm_Rx;
        if (isrx) {
            if (rx == 0) first = mi.addr;
            rx++;
        }
        if (rx > 2) break; /* the module after main */
        if (rx == 2 && code && (mi.perm & Perm_R)) {
            fprintf(t, "region +%llx size %llx perm %x at file %llx\n", (unsigned long long)(mi.addr - first),
                    (unsigned long long)mi.size, (unsigned)mi.perm, (unsigned long long)total);
            for (u64 o = 0; o < mi.size;) {
                const u64 n = mi.size - o < g.cfg.arena_bytes ? mi.size - o : g.cfg.arena_bytes;
                if (R_FAILED(svcReadDebugProcessMemory(g.cfg.arena, h, mi.addr + o, n))) memset(g.cfg.arena, 0, n);
                fwrite(g.cfg.arena, 1, n, b);
                o += n;
            }
            total += mi.size;
        }
        const u64 next = mi.addr + mi.size;
        if (next <= addr) break;
        addr = next;
    }
    svcCloseHandle(h); /* the game runs on */
    fprintf(t, "total %llx\n", (unsigned long long)total);
    fclose(b);
    fclose(t);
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
    if (ev->type == DebugEventType_ExitProcess) return false;
    if (ev->type != DebugEventType_Exception) return true;
    const u32 exc = ev->info.exception.type;
    if (exc == DebugException_DebuggerAttached || exc == DebugException_DebuggerBreak) return true;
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
    g.hits++;
    if (g.eng.bp[bp].rearm && g.rearm_at == 0) g.rearm_at = now_ms() + REARM_MS;
    if (!g.js_open) return true;
    ThreadContext ctx;
    if (R_FAILED(svcGetDebugThreadContext(&ctx, g.dbg, ev->thread_id, RegisterGroup_CpuAll))) return true;
    uint64_t regs[SAFIR_JS_REGS];
    for (int i = 0; i < 29; ++i) regs[i] = ctx.cpu_gprs[i].x;
    regs[29] = ctx.fp;
    regs[30] = ctx.lr;
    regs[31] = ctx.sp;
    regs[32] = ctx.pc.x;
    memcpy(g.raw[0], g.raw[1], sizeof(g.raw[1]));
    if (R_FAILED(svcReadDebugProcessMemory(g.raw[1], g.dbg, regs[0], sizeof(g.raw[1])))) memset(g.raw[1], 0, sizeof(g.raw[1]));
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
    g.attached = false;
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
    g.base = 0;
    g.rearm_at = 0;
    if (why) set_status("%s", why);
}

/* Prepares and attaches to the game in process pid. false: nothing to hook there.
 * *had_script: a script was found (a failure then is worth a report). */
static bool attach_inner(u64 pid, u64 title, const char *tid, char *ver, bool *had_script) {
    char script[200];
    *had_script = false;
    const bool have_ver = ver[0] != 0;
    unsigned arena_kb = 0;
    if (!script_for(title, script, sizeof(script), &arena_kb)) {
        set_status("No text hooks for %s", tid);
        return false;
    }
    if (arena_kb * 1024u > g.cfg.arena_bytes) {
        set_status("Text hooks: this game's script needs %u KB of script memory (%u KB here)", arena_kb,
                   (unsigned)(g.cfg.arena_bytes / 1024));
        return false;
    }
    *had_script = true;
    dump_code(pid, tid, have_ver ? ver : "unknown"); /* games with a script only */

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

    if (R_FAILED(svcDebugActiveProcess(&g.dbg, pid))) {
        g.dbg = INVALID_HANDLE;
        set_status("Text hooks: cannot attach (cheats on?)");
        js_shut();
        return false;
    }
    /* The attach events; the game stays stopped until the continue below. */
    bool is64 = true;
    DebugEventInfo ev;
    while (R_SUCCEEDED(svcGetDebugEvent(&ev, g.dbg)))
        if (ev.type == DebugEventType_CreateProcess) is64 = (ev.info.create_process.flags & 1) != 0;
    g.base = is64 ? first_code_base() : 0;
    if (!is64 || g.base == 0) {
        detach(is64 ? "Text hooks: no code module" : "Text hooks: 32-bit games are not supported");
        return false;
    }
    SafirHookOps ops = { NULL, proc_read, proc_write, proc_step };
    safir_hook_engine_init(&g.eng, &ops);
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
    g.pid = pid;
    g.title = title;
    g.hit_title = title;
    g.js_errors = 0;
    mutexLock(&g.mx);
    g.attached = true;
    g.session_gen++;
    g.text_title = title;
    safir_hook_text_reset(&g.text);
    mutexUnlock(&g.mx);
    set_status("Text hooks on: %u of %u (%s%s%s); code %s; insn %08x%s%s", armed, g.js.nhooks,
               have_ver ? ver : "version ?", other_ver ? ", script's own version" : from[0] ? ", moved from " : "",
               other_ver ? "" : from, layout, (unsigned)insn0, g.fix_note[0] ? "; " : "", g.fix_note);
    return true;
}

/* The status line with the hit counts and the last two hits (also the debug report's body). */
static void format_status(char *buf, size_t cap) {
    char hex[2][2 * sizeof(g.raw[0]) + 1];
    for (int h = 0; h < 2; ++h)
        for (size_t i = 0; i < sizeof(g.raw[0]); ++i) snprintf(hex[h] + 2 * i, 3, "%02x", g.raw[h][i]);
    snprintf(buf, cap, "%s; hits %u, sent %u, kept %u, errors %u%s%.48s; x0 %s then %s; sent \"%s\" then \"%s\"",
             g.status, g.hits, g.sent, g.kept, g.js_errors, g.js_errors ? ": " : "", g.js_errors ? g.js.err : "",
             hex[0], hex[1], g.last_sent[0], g.last_sent[1]);
}

/* A debug report (Settings: Send hook reports): kept until the game is not attached. */
static void report_compose(const char *tid, const char *ver) {
    char st[480];
    format_status(st, sizeof(st));
    snprintf(g.report, sizeof(g.report), "safir build " __DATE__ "\ntitle %s\nversion %s\nstatus %s\n", tid,
             ver[0] ? ver : "unknown", st);
}
static void report_send(void) {
    if (!g.report[0]) return;
    char note[96];
    safir_fix_report(g.report, strlen(g.report), note, sizeof(note));
    snprintf(g.fix_note, sizeof(g.fix_note), "%s", note);
    g.report[0] = 0;
}

static bool attach(u64 pid, u64 title) {
    char tid[17];
    snprintf(tid, sizeof(tid), "%016llX", (unsigned long long)title);
    if (!game_version(title, g.ver, sizeof(g.ver))) g.ver[0] = 0;
    g.fix_note[0] = 0;
    /* The fix server first (opt-in): the arena is free until the script engine opens. */
    if (g.fix_download) safir_fix_fetch(tid, g.ver, g.cfg.arena, g.cfg.arena_bytes, g.fix_note, sizeof(g.fix_note));
    fix_load(tid);
    bool had_script = false;
    const bool ok = attach_inner(pid, title, tid, g.ver, &had_script);
    fix_drop(); /* the script and the relocations are loaded */
    if (!ok) {
        if (had_script && g.fix_report && g.reported_pid != pid) {
            g.hits = g.sent = g.kept = 0;
            report_compose(tid, g.ver);
            g.reported_pid = pid;
            report_send();
        }
        if (g.fix_note[0]) {
            char st[sizeof(g.status)];
            snprintf(st, sizeof(st), "%s", g.status);
            set_status("%.200s; %s", st, g.fix_note);
        }
    }
    return ok;
}

/* sdmc:/switch/safir/cmd, written over FTP while the game runs:
 * "rehook", "reload", "restart", "unload", "show", "hide", "shot", "state", "key <NAME>".
 * Looked for every 300 ms; removed before it is acted on, so it is never acted on twice. */
#define CMD_PATH "sdmc:/switch/safir/cmd"
static uint64_t parse_cmd_key(const char *s) {
    static const struct { const char *name; uint64_t mask; } keys[] = {
        { "A", HidNpadButton_A }, { "B", HidNpadButton_B }, { "X", HidNpadButton_X }, { "Y", HidNpadButton_Y },
        { "L", HidNpadButton_L }, { "R", HidNpadButton_R }, { "ZL", HidNpadButton_ZL }, { "ZR", HidNpadButton_ZR },
        { "LEFT", HidNpadButton_Left }, { "RIGHT", HidNpadButton_Right },
        { "UP", HidNpadButton_Up }, { "DOWN", HidNpadButton_Down },
        { "PLUS", HidNpadButton_Plus }, { "MINUS", HidNpadButton_Minus },
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        if (strcmp(s, keys[i].name) == 0) return keys[i].mask;
    }
    return 0;
}

/* Test-only, renewed by an explicit command. No persistent settings or held
 * service handles. Like NOLED, report activity through idle:sys every 30s. */
static void report_activity(u64 t) {
    if (t >= g.awake_until || t < g.next_report) return;
    g.next_report = t + 30000;
    Service idle = {0};
    /* Tesla closes its SM session after initServices. */
    g.idle_rc = smInitialize();
    if (R_FAILED(g.idle_rc)) return;
    g.idle_rc = smGetService(&idle, "idle:sys");
    smExit();
    if (R_SUCCEEDED(g.idle_rc)) {
        g.idle_rc = serviceDispatch(&idle, 5);
        serviceClose(&idle);
        if (R_SUCCEEDED(g.idle_rc)) g.idle_reports++;
    }
}

static void write_hook_state_file(void) {
    FILE *f = fopen("sdmc:/switch/safir/hook_state.txt", "w");
    if (!f) return;
    const u64 now = now_ms();
    const unsigned remaining = g.awake_until > now ? (unsigned)((g.awake_until - now + 999) / 1000) : 0;
    if (!g.started) {
        fprintf(f, "open=1\ntitle_id=0000000000000000\nawake_seconds=%u\nidle_reports=%u\nidle_rc=0x%x\nstatus=text hooks off\n",
                remaining, g.idle_reports, (unsigned)g.idle_rc);
        fclose(f);
        return;
    }
    char st[sizeof(g.status)];
    mutexLock(&g.mx);
    snprintf(st, sizeof(st), "%s", g.status);
    const u64 tid = g.text_title ? g.text_title : g.title;
    const u32 seq = g.text.seq;
    mutexUnlock(&g.mx);
    SetSysSleepSettings sleep_cfg = {0};
    Result sleep_rc = setsysGetSleepSettings(&sleep_cfg);
    static const int handheld_min[] = {1, 3, 5, 10, 30, -1};
    static const int docked_min[] = {60, 120, 180, 360, 720, -1};
    fprintf(f, "open=%d\nawake_seconds=%u\nidle_reports=%u\nidle_rc=0x%x\n",
            (g.cfg.is_open && g.cfg.is_open()) ? 1 : 0, remaining, g.idle_reports, (unsigned)g.idle_rc);
    fprintf(f, "title_id=%016llX\nver=%s\nhits=%u\nsent=%u\nkept=%u\nerrors=%u\nseq=%u\nstatus=%s\n",
            (unsigned long long)tid, g.ver, g.hits, g.sent, g.kept,
            g.js_errors, (unsigned)seq, st);
    if (R_SUCCEEDED(sleep_rc) && (unsigned)sleep_cfg.handheld_sleep_plan < 6 &&
        (unsigned)sleep_cfg.console_sleep_plan < 6)
        fprintf(f, "handheld_sleep_minutes=%d\ndocked_sleep_minutes=%d\n",
                handheld_min[sleep_cfg.handheld_sleep_plan], docked_min[sleep_cfg.console_sleep_plan]);
    else
        fprintf(f, "sleep_query_error=0x%x\n", (unsigned)sleep_rc);
    fclose(f);
}

static void check_cmd(void (*on_restart)(void), void (*on_unload)(void)) {
    const u64 t = now_ms();
    if (t < g.next_cmd) return;
    g.next_cmd = t + 300;
    report_activity(t);
    FILE *f = fopen(CMD_PATH, "rb");
    if (!f) return;
    char b[128];
    const size_t n = fread(b, 1, sizeof(b) - 1, f);
    fclose(f);
    remove(CMD_PATH);
    b[n] = 0;
    bool will_open = g.cfg.is_open ? (g.cfg.is_open() != 0) : true;
    char *cur = b;
    while (*cur) {
        while (*cur == ' ' || *cur == '\t' || *cur == '\r' || *cur == '\n' || *cur == ';') cur++;
        if (!*cur) break;
        char *end = cur;
        while (*end && *end != '\r' && *end != '\n' && *end != ';') end++;
        char saved = *end;
        *end = 0;
        while (end > cur && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (strcmp(cur, "rehook") == 0) g.rehook = true;
        else if (strcmp(cur, "keepawake") == 0) {
            g.awake_until = t + 600000;
            g.next_report = t;
            report_activity(t);
        } else if (strcmp(cur, "allowidle") == 0) g.awake_until = 0;
        else if (strcmp(cur, "reload") == 0) g.reload = true;
        else if (strcmp(cur, "shot") == 0) g.shot = true;
        else if (strcmp(cur, "state") == 0) {
            g.state = true;
            write_hook_state_file();
        } else if (strcmp(cur, "show") == 0) {
            will_open = true;
            if (g.cfg.on_show) g.cfg.on_show();
        } else if (strcmp(cur, "hide") == 0) {
            if (will_open) g.hide = true;
        } else if (strncmp(cur, "key ", 4) == 0) {
            const char *arg = cur + 4;
            while (*arg == ' ' || *arg == '\t') arg++;
            const uint64_t km = parse_cmd_key(arg);
            if (km && will_open) g.key_mask |= km;
        } else if (strcmp(cur, "unload") == 0) {
            void (*fn)(void) = on_unload ? on_unload : g.cfg.on_unload;
            if (fn) fn();
        } else if (strcmp(cur, "restart") == 0 && on_restart) {
            on_restart();
        }
        cur = saved ? end + 1 : end;
    }
}

void text_hook_poll_cmd(void (*on_restart)(void), void (*on_unload)(void)) {
    if (!g.started) check_cmd(on_restart, on_unload); /* else the hook thread reads the cmd file */
}

static void hook_thread(void *arg) {
    (void)arg;
    g.dbg = INVALID_HANDLE;
    u64 next_check = 0, last_tick = 0;
    while (!g.quit) {
        check_cmd(g.cfg.on_restart, g.cfg.on_unload);
        if (g.rehook) { /* cmd file: new scripts or relocs.txt, read them again */
            g.rehook = false;
            if (g.dbg != INVALID_HANDLE) detach("Text hooks: rehook");
            g.failed_pid = 0;
            continue;
        }
        if (g.dbg == INVALID_HANDLE) {
            report_send(); /* a report kept while the game ran */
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
            detach(g.js_errors ? "Text hooks off (game exception)" : "Text hooks off");
            g.failed_pid = g.pid;
            continue;
        }
        const u64 t = now_ms();
        if (g.rearm_at && t >= g.rearm_at) {
            g.rearm_at = 0;
            safir_hook_engine_rearm(&g.eng);
        }
        if (t - last_tick >= 50) {
            last_tick = t;
            safir_js_tick(&g.js);
        }
        if (t >= next_check) { /* the game quit or another one runs */
            next_check = t + 1000;
            /* Hooks that hit but give no Japanese text: worth a report (sent once the game closes). */
            if (g.fix_report && g.reported_pid != g.pid && g.hits >= 4 && g.kept == 0) {
                char tid[17];
                snprintf(tid, sizeof(tid), "%016llX", (unsigned long long)g.title);
                report_compose(tid, g.ver);
                g.reported_pid = g.pid;
            }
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
    g.fix_download = cfg->fix_download != 0;
    g.fix_report = cfg->fix_report != 0;
    mutexInit(&g.mx);
    safir_hook_text_reset(&g.text);
    snprintf(g.status, sizeof(g.status), "Text hooks: starting");
    g.status_gen = 1;
    /* Above the game's threads so a stopped game waits as short as possible. */
    Result rc = threadCreate(&g.thread, hook_thread, NULL, NULL, STACK_BYTES, 0x2C, -2);
    if (R_SUCCEEDED(rc)) rc = threadStart(&g.thread);
    if (R_FAILED(rc)) {
        threadClose(&g.thread);
        return -1;
    }
    g.started = true;
    return 0;
}

void text_hook_rehook(void) {
    if (g.started) g.rehook = true; /* the hook thread detaches and attaches itself */
}

int text_hook_take_shot(void) {
    if (!g.shot) return 0;
    g.shot = false;
    return 1;
}

int text_hook_take_reload(void) {
    if (!g.reload) return 0;
    g.reload = false;
    return 1;
}

int text_hook_take_state(void) {
    if (!g.state) return 0;
    g.state = false;
    return 1;
}

int text_hook_take_hide(void) {
    if (!g.hide) return 0;
    g.hide = false;
    return 1;
}

uint64_t text_hook_take_key(void) {
    const uint64_t km = g.key_mask;
    g.key_mask = 0;
    return km;
}

void text_hook_set_online(int download, int report) {
    g.fix_download = download != 0; /* read at the next game start */
    g.fix_report = report != 0;
}

void text_hook_stop(void) {
    if (!g.started) return;
    g.quit = true;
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

void text_hook_status(char *buf, size_t cap, uint32_t *gen) {
    if (!g.started) {
        snprintf(buf, cap, "Text hooks off");
        if (gen) *gen = 0;
        return;
    }
    mutexLock(&g.mx);
    if (g.hits || g.js_errors) format_status(buf, cap);
    else snprintf(buf, cap, "%s", g.status);
    if (gen) *gen = g.status_gen + g.hits + g.sent + g.js_errors; /* changes with every count */
    mutexUnlock(&g.mx);
}
