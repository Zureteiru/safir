#ifndef SAFIR_HISTORY_H
#define SAFIR_HISTORY_H

/*
 * The last lines of the running game, so a line that has gone can still be looked up. One fixed
 * buffer: when it is full the oldest lines go. Pure C11, no locks (the caller has one).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAFIR_HISTORY_UNITS 4080u /* UTF-16 units, one more per line: about 100 lines of dialogue */

typedef struct SafirHistory {
    uint64_t title;
    uint32_t end;   /* number of the line that comes next; the newest is end - 1 */
    uint16_t count; /* lines kept: [end - count, end) */
    uint16_t used;  /* units in buf */
    uint16_t buf[SAFIR_HISTORY_UNITS]; /* oldest first: length, then the text */
} SafirHistory;

typedef enum SafirHistoryKind {
    SAFIR_HISTORY_LINE,  /* a line from the game's memory */
    SAFIR_HISTORY_GROWS, /* the newest line again, now with more text */
    SAFIR_HISTORY_SEEN,  /* read from the screen: the same line can differ in a few characters */
} SafirHistoryKind;

/* Adds a line ('\n' between its rows). Another title empties the list first. A line that is there
 * already (one of the last three) is not added again, and one that starts with the newest line (a
 * game that types its text out) replaces it. True when the list changed. */
bool safir_history_add(SafirHistory *h, uint64_t title, const uint32_t *cps, size_t n, SafirHistoryKind kind);

/* Line `id`, end - count <= id < end. Returns its code points, 0 when it is not there. */
size_t safir_history_get(const SafirHistory *h, uint32_t id, uint32_t *cps, size_t cap);

#ifdef __cplusplus
}
#endif
#endif
