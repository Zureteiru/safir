/*
 * Hooked text: clean-up, Japanese-only filter, joining the pieces of one message, and the
 * Shift-JIS (CP932) decoder the scripts' readShiftJisString/TextDecoder use.
 */
#include "safir_hook.h"
#include "safir_sjis_table.h"

#include <string.h>

size_t safir_hook_utf8_decode(const char *s, size_t len, uint32_t *out, size_t cap) {
    const uint8_t *p = (const uint8_t *)s, *end = p + len;
    size_t n = 0;
    while (p < end && n < cap) {
        uint32_t c = *p++;
        int more = 0;
        if (c < 0x80) more = 0;
        else if ((c & 0xE0) == 0xC0) { c &= 0x1F; more = 1; }
        else if ((c & 0xF0) == 0xE0) { c &= 0x0F; more = 2; }
        else if ((c & 0xF8) == 0xF0) { c &= 0x07; more = 3; }
        else { out[n++] = 0xFFFD; continue; }
        int ok = 1;
        for (int k = 0; k < more; ++k) {
            if (p >= end || (*p & 0xC0) != 0x80) { ok = 0; break; }
            c = (c << 6) | (*p++ & 0x3F);
        }
        out[n++] = ok ? c : 0xFFFD;
    }
    return n;
}

uint32_t safir_sjis_pair(uint8_t lead, uint8_t trail) {
    int li;
    if (lead >= 0x81 && lead <= 0x9F) li = lead - 0x81;
    else if (lead >= 0xE0 && lead <= 0xFC) li = lead - 0xE0 + 31;
    else return 0;
    if (trail < 0x40 || trail > 0xFC) return 0;
    return kSafirSjis[li][trail - 0x40];
}

size_t safir_sjis_decode(const uint8_t *s, size_t len, uint32_t *out, size_t cap) {
    size_t i = 0, n = 0;
    while (i < len && n < cap) {
        const uint8_t c = s[i];
        if (c < 0x80) { out[n++] = c; i++; continue; }
        if (c >= 0xA1 && c <= 0xDF) { out[n++] = 0xFF61u + (c - 0xA1u); i++; continue; } /* half-width kana */
        if (i + 1 < len) {
            const uint32_t u = safir_sjis_pair(c, s[i + 1]);
            if (u) { out[n++] = u; i += 2; continue; }
        }
        out[n++] = 0xFFFD;
        i++;
    }
    return n;
}

static bool is_kana(uint32_t c) {
    return (c >= 0x3041 && c <= 0x309F) || (c >= 0x30A0 && c <= 0x30FF && c != 0x30FB) || (c >= 0xFF66 && c <= 0xFF9D) ||
           (c >= 0x31F0 && c <= 0x31FF);
}
static bool is_kanji(uint32_t c) {
    return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || c == 0x3005 || (c >= 0xF900 && c <= 0xFAFF);
}
static bool is_space(uint32_t c) { return c == ' ' || c == '\t' || c == 0x3000 || c == 0xA0; }

bool safir_hook_is_japanese(const uint32_t *cps, size_t n) {
    size_t kanji = 0, letters = 0;
    for (size_t i = 0; i < n; ++i) {
        if (is_kana(cps[i])) return true;
        if (is_kanji(cps[i])) kanji++;
        if (!is_space(cps[i])) letters++;
    }
    /* No kana: Chinese, English, or a Japanese name such as 岡崎朋也. */
    return kanji > 0 && kanji == letters && letters <= SAFIR_HOOK_KANJI_NAME_MAX;
}

/* ASCII markup: <...>, {...} and [...] holding ASCII only (at most 64 characters). */
static size_t markup_len(const uint32_t *c, size_t i, size_t n) {
    uint32_t close;
    if (c[i] == '<') close = '>';
    else if (c[i] == '{') close = '}';
    else if (c[i] == '[') close = ']';
    else return 0;
    for (size_t k = i + 1; k < n && k - i <= 64; ++k) {
        if (c[k] == close) return k - i + 1;
        if (c[k] >= 0x80 || c[k] < 0x20) return 0;
    }
    return 0;
}

size_t safir_hook_clean_line(uint32_t *c, size_t n) {
    size_t w = 0;
    for (size_t i = 0; i < n;) {
        const size_t m = markup_len(c, i, n);
        if (m) { i += m; continue; }
        const uint32_t ch = c[i++];
        if (ch < 0x20 || ch == 0x7F || (ch >= 0x80 && ch < 0xA0) || ch == 0xFEFF || ch == 0xFFFD) continue;
        if (ch == 0x32A4) { /* Nippon Ichi's fonts draw a long dash as its parts: ㊤ ㊥.. ㊦ */
            size_t end = i;
            while (end < n && c[end] == 0x32A5) end++;
            if (end < n && c[end] == 0x32A6) {
                for (size_t k = end + 2 - i; k > 0; --k) c[w++] = 0x2015;
                i = end + 1;
                continue;
            }
        }
        c[w++] = ch;
    }
    size_t a = 0;
    while (a < w && is_space(c[a])) a++;
    while (w > a && is_space(c[w - 1])) w--;
    if (a) memmove(c, c + a, (w - a) * sizeof(uint32_t));
    return w - a;
}

void safir_hook_text_reset(SafirHookText *t) { memset(t, 0, sizeof(*t)); }

/* Is this line already in the message? */
static bool has_line(const SafirHookText *t, const uint32_t *l, size_t n) {
    size_t s = 0;
    for (size_t i = 0; i <= t->n; ++i) {
        if (i == t->n || t->cps[i] == '\n') {
            if (i - s == n && memcmp(t->cps + s, l, n * sizeof(uint32_t)) == 0) return true;
            s = i + 1;
        }
    }
    return false;
}

/* Start of the message's last line when l is that line and a few characters more, else t->n. */
static size_t grown_line(const SafirHookText *t, const uint32_t *l, size_t n) {
    size_t s = t->n;
    while (s > 0 && t->cps[s - 1] != '\n') s--;
    const size_t old = t->n - s;
    return old > 0 && n > old && n - old <= SAFIR_HOOK_GROW_MAX && memcmp(t->cps + s, l, old * sizeof(uint32_t)) == 0 ? s : t->n;
}

bool safir_hook_text_push(SafirHookText *t, const char *utf8, size_t len, uint64_t now_ms, uint32_t join_ms) {
    static const size_t kMax = 512;
    uint32_t in[512];
    const size_t n = safir_hook_utf8_decode(utf8, len, in, kMax);
    const bool new_message = t->n == 0 || now_ms - t->last_ms > join_ms;
    bool changed = false, started = false;
    size_t s = 0;
    for (size_t i = 0; i <= n; ++i) {
        if (i < n && in[i] != '\n' && in[i] != '\r') continue;
        size_t ln = safir_hook_clean_line(in + s, i - s);
        uint32_t *l = in + s;
        s = i + 1;
        if (ln == 0 || !safir_hook_is_japanese(l, ln)) continue;
        if (new_message && !started) { /* the first Japanese line of a new message replaces the old one */
            t->n = 0;
            started = true;
        }
        if (has_line(t, l, ln)) continue;
        const size_t at = grown_line(t, l, ln);
        const bool grows = at < t->n;
        if (at + (at && !grows ? 1 : 0) + ln > SAFIR_HOOK_TEXT_MAX) break;
        t->n = (uint16_t)at;
        if (at && !grows) t->cps[t->n++] = '\n';
        memcpy(t->cps + t->n, l, ln * sizeof(uint32_t));
        t->n = (uint16_t)(t->n + ln);
        changed = true;
    }
    if (started || changed) t->last_ms = now_ms;
    if (changed || (started && t->n == 0)) t->seq++;
    return changed;
}
