#include "safir_text.h"

size_t safir_utf8_encode(uint32_t cp, char out[4]) {
    if (cp <= 0x7F) {
        out[0] = (char)cp;
        return 1;
    } else if (cp <= 0x7FF) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp <= 0xFFFF) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    } else if (cp <= 0x10FFFF) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

size_t safir_text_line_to_utf8(const SafirTextLine *line, char *out_buf, size_t max_buf) {
    if (!line || !out_buf || max_buf == 0) return 0;
    size_t out_idx = 0;
    for (uint16_t i = 0; i < line->char_count; ++i) {
        char buf[4];
        size_t n = safir_utf8_encode(line->chars[i].codepoint, buf);
        if (out_idx + n >= max_buf) break;
        for (size_t b = 0; b < n; ++b) out_buf[out_idx++] = buf[b];
    }
    out_buf[out_idx] = '\0';
    return out_idx;
}

static bool one_of(uint32_t c, const uint32_t *set, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (set[i] == c) return true;
    return false;
}

static bool runs_on(const SafirTextRow *a, const SafirTextRow *b, size_t longest) {
    /* 。 ！ ？ 」 』 ） ! ? and 「 『 （ ( */
    static const uint32_t kEnd[] = { 0x3002, 0xFF01, 0xFF1F, 0x300D, 0x300F, 0xFF09, '!', '?' };
    static const uint32_t kOpen[] = { 0x300C, 0x300E, 0xFF08, '(' };
    if (a->n < 8 || a->n * 10 < longest * 7 || b->n == 0) return false;
    return !one_of(a->cps[a->n - 1], kEnd, sizeof(kEnd) / sizeof(kEnd[0])) &&
           !one_of(b->cps[0], kOpen, sizeof(kOpen) / sizeof(kOpen[0]));
}

void safir_text_same_text(const SafirTextRow *rows, size_t n, size_t at, size_t *first, size_t *last) {
    size_t longest = 0;
    for (size_t i = 0; i < n; ++i)
        if (rows[i].n > longest) longest = rows[i].n;
    *first = *last = at;
    while (*first > 0 && runs_on(&rows[*first - 1], &rows[*first], longest)) --*first;
    while (*last + 1 < n && runs_on(&rows[*last], &rows[*last + 1], longest)) ++*last;
}
