/*
 * Breakpoint state machine for text hooks (include/safir_hook.h).
 *
 * A hook is a break instruction written over a game instruction. When a thread reaches it,
 * the process stops and the kernel reports an undefined-instruction exception at that
 * address. Then: the original instruction goes back, the thread is set to single-step and the
 * process continues; the thread runs the original instruction once and stops again (a
 * hardware-breakpoint exception); the break instruction goes back in. Other threads may pass
 * the hook during that one step and are not seen: a rare missed line, never a crash.
 */
#include "safir_hook.h"

#include <string.h>

void safir_hook_engine_init(SafirHookEngine *e, const SafirHookOps *ops) {
    memset(e, 0, sizeof(*e));
    e->ops = *ops;
}

static int write_u32(SafirHookEngine *e, uint64_t addr, uint32_t v) {
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return e->ops.write(e->ops.user, addr, b, 4);
}

int safir_hook_engine_add(SafirHookEngine *e, uint64_t addr, uint32_t id) {
    if (e->n >= SAFIR_HOOK_MAX_BP || (addr & 3) != 0) return -1;
    for (unsigned i = 0; i < e->n; ++i)
        if (e->bp[i].addr == addr) return -1;
    uint8_t b[4];
    if (e->ops.read(e->ops.user, addr, b, 4) != 0) return -1;
    const uint32_t orig = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    if (orig == SAFIR_HOOK_BRK_A64) return -1; /* someone else's break: leave it alone */
    if (write_u32(e, addr, SAFIR_HOOK_BRK_A64) != 0) return -1;
    SafirHookBp *bp = &e->bp[e->n++];
    memset(bp, 0, sizeof(*bp));
    bp->addr = addr;
    bp->orig = orig;
    bp->id = id;
    bp->armed = 1;
    return 0;
}

SafirHookEvent safir_hook_engine_exception(SafirHookEngine *e, uint64_t thread_id, uint32_t exc_type,
                                           uint64_t exc_addr, int *bp_out) {
    if (bp_out) *bp_out = -1;
    if (exc_type == SAFIR_DBG_EXC_UNDEFINED_INSTRUCTION || exc_type == SAFIR_DBG_EXC_BREAKPOINT) {
        for (unsigned i = 0; i < e->n; ++i) {
            SafirHookBp *bp = &e->bp[i];
            if (!bp->armed || bp->addr != exc_addr) continue;
            /* Our break: run the original instruction once, by single-stepping this thread. */
            if (write_u32(e, bp->addr, bp->orig) != 0) return SAFIR_HOOK_EV_OTHER;
            bp->armed = 0;
            if (e->ops.single_step(e->ops.user, thread_id) == 0) {
                bp->step_tid = thread_id;
            } else {
                bp->step_tid = 0; /* no step: the hook goes back in later (safir_hook_engine_rearm) */
                bp->rearm = 1;
                e->lost++;
            }
            e->hits++;
            if (bp_out) *bp_out = (int)i;
            return SAFIR_HOOK_EV_HIT;
        }
    }
    if (exc_type == SAFIR_DBG_EXC_BREAKPOINT) {
        for (unsigned i = 0; i < e->n; ++i) {
            SafirHookBp *bp = &e->bp[i];
            if (bp->step_tid == 0 || bp->step_tid != thread_id) continue;
            bp->step_tid = 0;
            if (bp->rest_until) { /* it rests: safir_hook_engine_wake() puts the break back */ }
            else if (write_u32(e, bp->addr, SAFIR_HOOK_BRK_A64) == 0) bp->armed = 1;
            else e->lost++;
            e->steps++;
            if (bp_out) *bp_out = (int)i;
            return SAFIR_HOOK_EV_STEP;
        }
    }
    return SAFIR_HOOK_EV_OTHER;
}

void safir_hook_engine_restore_all(SafirHookEngine *e) {
    for (unsigned i = 0; i < e->n; ++i) {
        SafirHookBp *bp = &e->bp[i];
        if (bp->armed && write_u32(e, bp->addr, bp->orig) == 0) bp->armed = 0;
        bp->step_tid = 0;
        bp->rearm = 0;
        bp->rest_until = 0;
    }
}

bool safir_hook_engine_busy(SafirHookEngine *e, int bp, uint64_t now_ms) {
    if (bp < 0 || (unsigned)bp >= e->n) return false;
    SafirHookBp *b = &e->bp[bp];
    if (now_ms - b->since >= SAFIR_HOOK_BUSY_MS) { /* a whole window with few hits: calm */
        b->rest_ms = 0;
        b->hot = 0;
        b->since = now_ms;
    }
    if (++b->hot < SAFIR_HOOK_BUSY_HITS) return false;
    b->rest_ms = (uint16_t)(!b->rest_ms ? SAFIR_HOOK_REST_MS
                            : b->rest_ms * 2 > SAFIR_HOOK_REST_MAX_MS ? SAFIR_HOOK_REST_MAX_MS : b->rest_ms * 2);
    b->hot = 0;
    b->since = b->rest_until = now_ms + b->rest_ms;
    e->rests++;
    return true;
}

bool safir_hook_engine_wake(SafirHookEngine *e, uint64_t now_ms) {
    bool resting = false;
    for (unsigned i = 0; i < e->n; ++i) {
        SafirHookBp *bp = &e->bp[i];
        if (!bp->rest_until) continue;
        if (now_ms < bp->rest_until || bp->step_tid) { resting = true; continue; }
        bp->rest_until = 0;
        bp->rearm = 0;
        if (bp->armed) continue;
        if (write_u32(e, bp->addr, SAFIR_HOOK_BRK_A64) == 0) { bp->armed = 1; bp->since = now_ms; }
        else e->lost++;
    }
    return resting;
}

unsigned safir_hook_engine_rearm(SafirHookEngine *e) {
    unsigned n = 0;
    for (unsigned i = 0; i < e->n; ++i) {
        SafirHookBp *bp = &e->bp[i];
        if (!bp->rearm || bp->rest_until) continue;
        bp->rearm = 0;
        if (write_u32(e, bp->addr, SAFIR_HOOK_BRK_A64) == 0) { bp->armed = 1; n++; }
    }
    return n;
}

unsigned safir_hook_engine_pending_steps(const SafirHookEngine *e) {
    unsigned n = 0;
    for (unsigned i = 0; i < e->n; ++i) n += e->bp[i].step_tid != 0;
    return n;
}
