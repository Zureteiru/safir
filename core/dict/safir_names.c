/* core/dict/safir_names.c: names of people and places (include/safir_names.h). */
#include "safir_names.h"
#include "safir_text.h"

#include <string.h>

#define BUCKETS 65536u
#define TABLE_AT 8u
#define FNV_START 2166136261u

static uint32_t fnv(uint32_t h, const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

static bool read_at(SafirNames *nm, uint32_t at, void *dst, size_t n) {
    return fseek(nm->f, (long)at, SEEK_SET) == 0 && fread(dst, 1, n, nm->f) == n;
}

bool safir_names_open(SafirNames *nm, const char *path) {
    memset(nm, 0, sizeof(*nm));
    nm->f = fopen(path, "rb");
    if (!nm->f) return false;
    setvbuf(nm->f, NULL, _IONBF, 0); /* every read is a few bytes or a bucket, never the next one */
    char magic[4];
    uint32_t end = 0;
    if (!read_at(nm, 0, magic, 4) || memcmp(magic, "SN01", 4) != 0 || !read_at(nm, 4, &nm->games, 4) ||
        !read_at(nm, TABLE_AT + 4u * BUCKETS, &end, 4)) {
        safir_names_close(nm);
        return false;
    }
    nm->games_at = (end + 7u) & ~7u;
    return true;
}

void safir_names_close(SafirNames *nm) {
    if (nm->f) fclose(nm->f);
    memset(nm, 0, sizeof(*nm));
}

void safir_names_title(SafirNames *nm, uint64_t title) {
    if (!nm->f || nm->title == title) return;
    nm->title = title;
    nm->n = 0;
    struct { uint64_t title; uint32_t at, n; } g;
    for (uint32_t lo = 0, hi = nm->games; lo < hi;) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (!read_at(nm, nm->games_at + mid * (uint32_t)sizeof(g), &g, sizeof(g))) return;
        if (g.title == title) {
            if (g.n <= SAFIR_NAMES_GAME && read_at(nm, g.at, nm->hash, g.n * sizeof(uint32_t))) nm->n = (uint16_t)g.n;
            return;
        }
        if (g.title < title) lo = mid + 1;
        else hi = mid;
    }
}

static bool game_has(const SafirNames *nm, uint32_t h) {
    size_t lo = 0, hi = nm->n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (nm->hash[mid] == h) return true;
        if (nm->hash[mid] < h) lo = mid + 1;
        else hi = mid;
    }
    return false;
}

/* The first characters of a text as UTF-8; end[k] = bytes of the first k. */
typedef struct {
    char s[SAFIR_NAMES_KEY * 4];
    uint8_t end[SAFIR_NAMES_KEY + 1];
    size_t n;
} Start;
static void start_of(Start *t, const uint32_t *cps, size_t n) {
    size_t at = 0;
    t->end[0] = 0;
    for (t->n = 0; t->n < n && t->n < SAFIR_NAMES_KEY; ++t->n) {
        if (cps[t->n] <= 0x20) break;
        at += safir_utf8_encode(cps[t->n], t->s + at);
        t->end[t->n + 1] = (uint8_t)at;
    }
}

/* Reads the bucket of hash h. Returns its bytes, 0 when it is empty. */
static size_t bucket(SafirNames *nm, uint32_t h, char *buf) {
    uint32_t pos[2];
    if (!read_at(nm, TABLE_AT + 4u * (h >> 16), pos, sizeof(pos))) return 0;
    if (pos[1] <= pos[0] || pos[1] - pos[0] > SAFIR_NAMES_BUCKET) return 0;
    const size_t n = pos[1] - pos[0];
    return read_at(nm, pos[0], buf, n) ? n : 0;
}

static bool is_hiragana(uint32_t c) { return c >= 0x3041 && c <= 0x3096; }

/* The rest of a row, "reading TAB glosses". */
static void take(SafirName *o, const char *row, const char *end) {
    const char *tab = (const char *)memchr(row, '\t', (size_t)(end - row));
    if (!tab) tab = end;
    size_t n = (size_t)(tab - row);
    if (n >= sizeof(o->reading)) n = 0; /* never half a reading */
    memcpy(o->reading, row, n);
    o->reading[n] = 0;
    n = 0;
    for (const char *p = tab + 1; p < end && n + 1 < sizeof(o->gloss); ++p) o->gloss[n++] = *p == ';' ? '\n' : *p;
    while (tab + 1 + n < end && n && ((uint8_t)tab[1 + n] & 0xC0) == 0x80) --n; /* cut before a character */
    o->gloss[n] = 0;
}

/* JMnedict names that t starts with, short ones first. out NULL: 1 when the whole of t is one. */
static size_t dictionary(SafirNames *nm, const Start *t, SafirName *out, size_t max) {
    char buf[SAFIR_NAMES_BUCKET];
    size_t found = 0;
    for (size_t k = 1; k <= t->n; ++k) {
        const size_t n = bucket(nm, fnv(FNV_START, t->s, t->end[k]), buf);
        bool deeper = false;
        for (const char *row = buf, *end; row < buf + n; row = end + 1) {
            end = (const char *)memchr(row, '\n', (size_t)(buf + n - row));
            if (!end) break;
            if (*row == '\1') {
                deeper |= (size_t)(end - row) == t->end[k] + 1u && memcmp(row + 1, t->s, t->end[k]) == 0;
                continue;
            }
            const char *tab = (const char *)memchr(row, '\t', (size_t)(end - row));
            const size_t bytes = tab ? (size_t)(tab - row) : 0;
            size_t chars = k;
            while (chars <= t->n && t->end[chars] < bytes) ++chars;
            if (!bytes || chars > t->n || t->end[chars] != bytes || memcmp(row, t->s, bytes) != 0) continue;
            if (!out) {
                if (chars == t->n) return 1;
                continue;
            }
            if (found == max) { /* the longest ones stay */
                memmove(out, out + 1, (max - 1) * sizeof(*out));
                --found;
            }
            size_t at = found++;
            while (at && out[at - 1].chars > chars) {
                out[at] = out[at - 1];
                --at;
            }
            out[at].chars = (uint8_t)chars;
            out[at].game = false;
            take(&out[at], tab + 1, end);
        }
        if (!deeper) break;
    }
    return found;
}

size_t safir_names_find(SafirNames *nm, const uint32_t *cps, size_t n, SafirName *out, size_t max) {
    if (!nm->f || n == 0 || max == 0) return 0;
    Start t;
    start_of(&t, cps, n);
    size_t found = 0;
    char tid[18];
    snprintf(tid, sizeof(tid), "%016llX\t", (unsigned long long)nm->title);
    for (size_t k = t.n; k >= 1 && found < max; --k) {
        if (!nm->n || !game_has(nm, fnv(FNV_START, t.s, t.end[k]))) continue;
        char buf[SAFIR_NAMES_BUCKET];
        const size_t bytes = bucket(nm, fnv(fnv(FNV_START, tid, 17), t.s, t.end[k]), buf);
        for (const char *row = buf, *end; row < buf + bytes; row = end + 1) {
            end = (const char *)memchr(row, '\n', (size_t)(buf + bytes - row));
            if (!end) break;
            const size_t key = 17u + t.end[k];
            if ((size_t)(end - row) <= key || memcmp(row, tid, 17) != 0 || memcmp(row + 17, t.s, t.end[k]) != 0 || row[key] != '\t') continue;
            out[found].chars = (uint8_t)k;
            out[found].game = true;
            take(&out[found++], row + key + 1, end);
            break;
        }
    }
    const size_t own = found;
    if (is_hiragana(cps[0])) return found; /* a name for nearly every particle */
    found += dictionary(nm, &t, out + found, max - found);
    for (size_t a = own, b = found; a + 1 < b; ++a) { /* longer before shorter */
        const SafirName s = out[a];
        out[a] = out[--b];
        out[b] = s;
    }
    return found;
}

/* ---- names in the word split ---- */

static bool is_kanji(uint32_t c) {
    return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || c == 0x3005 || c == 0x30F6;
}
static bool is_katakana(uint32_t c) { return c >= 0x30A1 && c <= 0x30FC && c != 0x30FB; }
static bool is_number(uint32_t c) {
    static const uint16_t k[] = { 0x4E00, 0x4E8C, 0x4E09, 0x56DB, 0x4E94, 0x516D, 0x4E03, 0x516B, 0x4E5D, 0x5341, 0x767E, 0x5343, 0x4E07, 0x7B2C, 0x4F55 };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i)
        if (c == k[i]) return true;
    return false;
}

/* Does the text go on with さん, くん, ちゃん, さま, 様, 君, 氏, 殿, 嬢, 先輩, 先生? */
static bool is_title(const uint32_t *c, size_t n) {
    static const uint16_t k[][4] = {
        { 0x3055, 0x3093 }, { 0x304F, 0x3093 }, { 0x3061, 0x3083, 0x3093 }, { 0x3055, 0x307E }, { 0x69D8 }, { 0x541B },
        { 0x6C0F }, { 0x6BBF }, { 0x5B22 }, { 0x5148, 0x8F29 }, { 0x5148, 0x751F },
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        size_t m = 0;
        while (m < 4 && k[i][m] && m < n && c[m] == k[i][m]) ++m;
        if (m == 4 || !k[i][m]) return true;
    }
    return false;
}

static bool is_name(SafirNames *nm, const uint32_t *cps, size_t n) {
    Start t;
    start_of(&t, cps, n);
    return t.n == n && dictionary(nm, &t, NULL, 0) != 0;
}

/* The spans over [at, at + len) become one name. Returns the new number of spans. */
static size_t join(SafirSpan *s, size_t count, size_t max, size_t at, size_t len) {
    size_t a = 0;
    while (a < count && s[a].start < at) ++a;
    size_t b = a;
    while (b < count && s[b].start < at + len) ++b;
    if (a == b && count == max) return count;
    memmove(s + a + 1, s + b, (count - b) * sizeof(*s));
    s[a].start = (uint16_t)at;
    s[a].len = (uint16_t)len;
    s[a].name = true;
    return count - (b - a) + 1;
}

/* The span at this character; NULL in a gap. */
static const SafirSpan *span_at(const SafirSpan *s, size_t count, size_t at) {
    for (size_t i = 0; i < count && s[i].start <= at; ++i)
        if (at < (size_t)s[i].start + s[i].len) return &s[i];
    return NULL;
}
/* No word goes over this place. */
static bool edge(const SafirSpan *s, size_t count, size_t at) {
    const SafirSpan *w = span_at(s, count, at);
    return !w || w->start == at;
}

size_t safir_names_split(SafirNames *nm, const uint32_t *cps, size_t n, SafirSpan *s, size_t count, size_t max) {
    if (!nm->f) return count;
    /* The characters of the game. */
    for (size_t i = 0; nm->n && i < n;) {
        size_t len = 0;
        if (edge(s, count, i) && !(is_katakana(cps[i]) && i && is_katakana(cps[i - 1]))) {
            Start t;
            start_of(&t, cps + i, n - i);
            for (len = t.n; len; --len) {
                if (!game_has(nm, fnv(FNV_START, t.s, t.end[len])) || (i + len < n && !edge(s, count, i + len))) continue;
                if (i + len < n && is_katakana(cps[i + len]) && is_katakana(cps[i + len - 1])) continue;
                /* Two hiragana that are a word too (あゆ, まい) are the name only when alone. */
                const SafirSpan *w = span_at(s, count, i);
                if (len <= 2 && len < n && is_hiragana(cps[i]) && is_hiragana(cps[i + len - 1]) && w && w->len == len) continue;
                break;
            }
        }
        if (len) count = join(s, count, max, i, len);
        i += len ? len : 1;
    }
    /* Runs of kanji: all of a run that the dictionary took one by one, or the end of any run in
     * front of a title. And katakana that no word has. */
    for (size_t i = 0, end; i < n; i = end) {
        end = i + 1;
        if (is_kanji(cps[i])) {
            size_t pieces = 0, longest = 0;
            for (end = i; end < n && is_kanji(cps[end]);) {
                const SafirSpan *w = span_at(s, count, end);
                if (w && (w->name || w->start + (size_t)w->len > n || !is_kanji(cps[w->start + w->len - 1u]))) break;
                if (end > i && is_title(cps + end, n - end)) break;
                const size_t len = w ? (size_t)w->start + w->len - end : 1;
                if (len > longest) longest = len;
                ++pieces;
                end += len;
            }
            if (end == i) { /* a word that is not a run: past it */
                const SafirSpan *w = span_at(s, count, i);
                end = w ? (size_t)w->start + w->len : i + 1;
                continue;
            }
            if (pieces < 2) continue;
            const bool title = end < n && is_title(cps + end, n - end);
            if ((longest > 1 && !title) || is_number(cps[i])) continue;
            for (size_t at = i; at + 2 <= end; ++at) {
                if (!edge(s, count, at)) continue;
                const SafirSpan *w = span_at(s, count, at);
                if (w && (size_t)w->start + w->len == end) break; /* one word already */
                if (end - at <= 5 && is_name(nm, cps + at, end - at)) {
                    count = join(s, count, max, at, end - at);
                    break;
                }
                if (!title) break;
            }
        } else if (is_katakana(cps[i]) && !span_at(s, count, i)) {
            while (end < n && is_katakana(cps[end]) && !span_at(s, count, end)) ++end;
            const bool whole = (i == 0 || !is_katakana(cps[i - 1])) && (end == n || !is_katakana(cps[end]));
            if (whole && end - i >= 3 && is_name(nm, cps + i, end - i)) count = join(s, count, max, i, end - i);
        }
    }
    return count;
}
