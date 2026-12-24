/*
 * switch/scan_threads.c
 *
 * See scan_threads.h.
 */
#include "scan_threads.h"

#include <stdbool.h>
#include <switch.h>

#define HELPER_STACK 0x8000
/* Just above a game's usual threads (0x2C): HOS does not time-slice, so at a lower priority a
 * busy game would stop a helper in the middle of a line and the scan would wait for it. A scan
 * takes the cores for a few hundred ms, while the player looks at the popup. */
#define HELPER_PRIO 0x2B

typedef struct {
    SafirOcrItem item;
    void *user;
    int count, next;
} Job;
typedef struct {
    Job *job;
    int worker;
} Helper;

static void take_items(Job *j, int worker) {
    for (;;) {
        const int i = __atomic_fetch_add(&j->next, 1, __ATOMIC_RELAXED);
        if (i >= j->count) return;
        j->item(j->user, worker, i);
    }
}

static void helper_main(void *arg) {
    Helper *h = (Helper *)arg;
    take_items(h->job, h->worker);
}

void scan_threads_run(SafirOcrItem item, void *user, int count, int workers) {
    static const int cores[SAFIR_OCR_MAX_WORKERS - 1] = { 1, 2, 0 };
    Job job = { item, user, count, 0 };
    Helper h[SAFIR_OCR_MAX_WORKERS - 1];
    Thread th[SAFIR_OCR_MAX_WORKERS - 1];
    bool live[SAFIR_OCR_MAX_WORKERS - 1] = { false };
    for (int k = 0; k + 1 < workers; ++k) {
        h[k].job = &job;
        h[k].worker = k + 1;
        if (R_FAILED(threadCreate(&th[k], helper_main, &h[k], NULL, HELPER_STACK, HELPER_PRIO, cores[k]))) continue;
        live[k] = R_SUCCEEDED(threadStart(&th[k]));
        if (!live[k]) threadClose(&th[k]);
    }
    take_items(&job, 0);
    for (int k = 0; k + 1 < workers; ++k) {
        if (!live[k]) continue;
        threadWaitForExit(&th[k]);
        threadClose(&th[k]);
    }
}
