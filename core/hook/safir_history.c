/* core/hook/safir_history.c: the last lines of the game (include/safir_history.h). */
#include "safir_history.h"
#include "safir_hook.h"
#include "safir_hook_find.h"

#include <string.h>

#define LAST 3u /* lines compared with a new one */

static size_t units(uint32_t c) { return c >= 0x10000 ? 2 : 1; }

/* Where line number k (0 = oldest) starts in buf. */
static size_t start_of(const SafirHistory *h, unsigned k) {
    size_t at = 0;
    while (k--) at += 1u + h->buf[at];
    return at;
}

static bool blank(uint32_t c) { return c == '\n' || c == ' ' || c == 0x3000; }

/* The characters both texts start with, without spaces and row ends: a is all of b's start (1), the
 * same text (2), or neither (0). */
static int starts(const uint32_t *a, size_t na, const uint32_t *b, size_t nb) {
    size_t i = 0, k = 0;
    for (;;) {
        while (i < na && blank(a[i])) ++i;
        while (k < nb && blank(b[k])) ++k;
        if (i == na) return k == nb ? 2 : 1;
        if (k == nb || a[i] != b[k]) return 0;
        ++i;
        ++k;
    }
}

static void drop_newest(SafirHistory *h) {
    h->used = (uint16_t)start_of(h, h->count - 1u);
    h->count--;
    h->end--;
}

bool safir_history_add(SafirHistory *h, uint64_t title, const uint32_t *cps, size_t n, SafirHistoryKind kind) {
    if (h->title != title) {
        h->title = title;
        h->count = h->used = 0; /* the numbers go on: an open list never shows another line under one */
    }
    while (n && blank(cps[n - 1])) --n;
    while (n && blank(cps[0])) ++cps, --n;
    if (n > SAFIR_HOOK_TEXT_MAX) n = SAFIR_HOOK_TEXT_MAX;
    size_t need = 1;
    for (size_t i = 0; i < n; ++i) need += units(cps[i]);
    if (n == 0) return false;

    uint32_t old[SAFIR_HOOK_TEXT_MAX];
    bool replace = kind == SAFIR_HISTORY_GROWS && h->count > 0;
    for (unsigned k = 0; k < LAST && k < h->count; ++k) {
        const size_t no = safir_history_get(h, h->end - 1u - k, old, SAFIR_HOOK_TEXT_MAX);
        const int s = starts(old, no, cps, n);
        if (s == 2) return false;
        if (k == 0 && s == 1) replace = true;
        /* OCR again: the longer reading of the same line stays. */
        if (kind == SAFIR_HISTORY_SEEN && !s && safir_find_same(old, no, cps, n) && safir_find_same(cps, n, old, no)) {
            if (k > 0 || n <= no + 2) return false;
            replace = true;
        }
    }
    if (replace) drop_newest(h);
    while (h->count && h->used + need > SAFIR_HISTORY_UNITS) {
        const size_t first = 1u + h->buf[0];
        memmove(h->buf, h->buf + first, (h->used - first) * sizeof(h->buf[0]));
        h->used = (uint16_t)(h->used - first);
        h->count--;
    }
    uint16_t *p = h->buf + h->used;
    *p++ = (uint16_t)(need - 1u);
    for (size_t i = 0; i < n; ++i) {
        const uint32_t c = cps[i];
        if (units(c) == 1) {
            *p++ = (uint16_t)c;
        } else {
            *p++ = (uint16_t)(0xD800u + ((c - 0x10000u) >> 10));
            *p++ = (uint16_t)(0xDC00u + (c & 0x3FFu));
        }
    }
    h->used = (uint16_t)(h->used + need);
    h->count++;
    h->end++;
    return true;
}

size_t safir_history_get(const SafirHistory *h, uint32_t id, uint32_t *cps, size_t cap) {
    const uint32_t k = id - (h->end - h->count);
    if (k >= h->count) return 0;
    const uint16_t *p = h->buf + start_of(h, k);
    const uint16_t *e = p + 1 + *p;
    size_t n = 0;
    for (++p; p < e && n < cap; ++p) {
        uint32_t c = *p;
        if (c >= 0xD800 && c < 0xDC00 && p + 1 < e) c = 0x10000u + ((c - 0xD800u) << 10) + (*++p - 0xDC00u);
        cps[n++] = c;
    }
    return n;
}
