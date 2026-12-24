/*
 * core/hook/safir_hook_find.c
 *
 * See include/safir_hook_find.h.
 */
#include "safir_hook_find.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "safir_hook.h"
#include "safir_text.h"

#define MAX_OFF 0x1000u /* a pointer to an object: the text, or the next pointer, is at most this far in */
#define MAX_MODULE 0x40000000u /* a module and its data are never larger */
#define MAX_WAYS 4
#define MIN_PAIRS 5 /* pairs of neighbouring characters that make a string the line */
#define READ_CHARS 256

/* ---- Text in memory ---- */

static bool kana_or_kanji(uint32_t c) {
    return (c >= 0x3041 && c <= 0x30FF && c != 0x30FB) || (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) ||
           c == 0x3005;
}

size_t safir_text_path_read(const SafirFindOps *ops, uint64_t addr, SafirTextEnc enc, uint32_t *out, size_t cap) {
    uint8_t b[READ_CHARS * 4];
    const size_t unit = enc == SAFIR_ENC_UTF32 ? 4 : enc == SAFIR_ENC_UTF16 ? 2 : 1;
    size_t have = 0, end = 0;
    bool closed = false;
    while (!closed && have < sizeof(b)) {
        size_t n = sizeof(b) / 4;
        const size_t room = 0x1000 - (size_t)((addr + have) & 0xFFF); /* never over the end of a mapped page */
        if (n > room) n = room;
        if (n > sizeof(b) - have) n = sizeof(b) - have;
        if (ops->read(ops->user, addr + have, b + have, n) != 0) break;
        have += n;
        for (; end + unit <= have; end += unit) {
            uint32_t z = 0;
            memcpy(&z, b + end, unit);
            if (z == 0) {
                closed = true;
                break;
            }
        }
    }
    if (end == 0) return 0;
    if (enc == SAFIR_ENC_UTF8) return safir_hook_utf8_decode((const char *)b, end, out, cap);
    if (enc == SAFIR_ENC_SJIS) return safir_sjis_decode(b, end, out, cap);
    size_t k = 0;
    for (size_t i = 0; i + unit <= end && k < cap; i += unit) {
        uint32_t c = 0;
        memcpy(&c, b + i, unit);
        if (enc == SAFIR_ENC_UTF16 && c >= 0xD800 && c < 0xDC00 && i + 4 <= end) {
            uint16_t lo;
            memcpy(&lo, b + i + 2, 2);
            if (lo >= 0xDC00 && lo < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00u);
                i += 2;
            }
        }
        out[k++] = c > 0x10FFFF ? 0xFFFD : c;
    }
    return k;
}

static bool ascii_word(uint32_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}
/* Where `close` is, looking from i on (n: not within `max` characters). */
static size_t find_cp(const uint32_t *c, size_t i, size_t n, uint32_t close, size_t max) {
    for (size_t k = i; k < n && k - i <= max; ++k)
        if (c[k] == close) return k;
    return n;
}

size_t safir_text_path_clean(uint32_t *c, size_t n) {
    size_t w = 0;
    for (size_t i = 0; i < n;) {
        const uint32_t ch = c[i];
        size_t end;
        if (ch == '@' && (w == 0 || c[w - 1] < 0x20) && i + 1 < n && !ascii_word(c[i + 1]) && (end = find_cp(c, i + 1, n, '@', 16)) < n) {
            i = end + 1; /* @speaker@ */
        } else if ((ch == '\\' || ch == '#') && i + 1 < n && c[i + 1] == 'n' && !(i + 2 < n && ascii_word(c[i + 2]))) {
            c[w++] = '\n';
            i += 2;
        } else if (ch == '<' && (end = find_cp(c, i + 1, n, '>', 64)) < n) {
            i = end + 1;
        } else if (ch == '[' || ch == '{') {
            /* [word/reading], {word|reading}, or a command */
            const uint32_t close = ch == '[' ? ']' : '}';
            end = find_cp(c, i + 1, n, close, 64);
            size_t sep = i + 1;
            while (sep < end && c[sep] != '/' && c[sep] != '|' && c[sep] != ',' && c[sep] != ':') ++sep;
            bool text = false;
            for (size_t k = i + 1; k < sep; ++k) text |= c[k] >= 0x3000;
            if (end == n || (text && sep == end)) {
                c[w++] = c[i++]; /* brackets of the line itself */
            } else {
                for (size_t k = i + 1; text && k < sep; ++k) c[w++] = c[k];
                i = end + 1;
            }
        } else if (ch == '$' && i + 1 < n && c[i + 1] == '[') {
            i += 2; /* $[word$/reading$] */
        } else if (ch == '$' && i + 1 < n && c[i + 1] == '/') {
            end = find_cp(c, i + 2, n, ']', 32);
            i = end < n ? end + 1 : i + 2;
        } else if (ch == '\\' || ((ch == '#' || ch == '%' || ch == '$' || ch == '@') && i + 1 < n && ascii_word(c[i + 1]))) {
            for (++i; i < n && ascii_word(c[i]); ++i) {} /* a command; its [word,reading] comes next */
            if (ch == '%' && (end = find_cp(c, i, n, ';', 4)) < n && (end == i || c[i] == '-')) i = end + 1; /* %p-1; */
        } else if ((ch == '|' || ch == 0xFF5C) && find_cp(c, i + 1, n, 0x300A, 12) < n) {
            end = find_cp(c, i + 1, n, 0x300A, 12); /* |word<<reading>> */
            for (++i; i < end; ++i) c[w++] = c[i];
            end = find_cp(c, i, n, 0x300B, 24);
            i = end < n ? end + 1 : i;
        } else {
            c[w++] = c[i++];
        }
    }
    return w;
}

bool safir_text_path_resolve(const SafirFindOps *ops, const SafirTextPath *p, uint64_t module, uint64_t heap, uint64_t *addr) {
    uint64_t a = (p->heap ? heap : module) + p->off[0];
    for (unsigned i = 1; i < p->n; ++i) {
        uint64_t v = 0;
        if (ops->read(ops->user, a, &v, sizeof(v)) != 0 || v < 0x10000) return false;
        a = v + p->off[i];
    }
    *addr = a;
    return true;
}

static const char *const kEnc[SAFIR_ENC_COUNT] = { "utf16", "utf8", "sjis", "utf32" };

int safir_text_path_format(const char *tid, const char *ver, const SafirTextPath *p, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s %s %s %c+%llx", tid, ver, kEnc[p->enc], p->heap ? 'h' : 'm', (unsigned long long)p->off[0]);
    for (unsigned i = 1; i < p->n && n > 0 && (size_t)n < cap; ++i)
        n += snprintf(out + n, cap - (size_t)n, " %llx", (unsigned long long)p->off[i]);
    if (p->proven && n > 0 && (size_t)n < cap) n += snprintf(out + n, cap - (size_t)n, " ok");
    return n > 0 && (size_t)n < cap ? n : -1;
}

bool safir_text_path_parse(const char *line, char tid[17], char ver[24], SafirTextPath *p) {
    char t[24], v[24], enc[8], root;
    int used = 0;
    unsigned long long off = 0;
    memset(p, 0, sizeof(*p));
    if (line[0] == '#' || sscanf(line, "%23s %23s %7s %c+%llx%n", t, v, enc, &root, &off, &used) != 5) return false;
    if (strlen(t) != 16 || (root != 'm' && root != 'h')) return false;
    unsigned e = 0;
    while (e < SAFIR_ENC_COUNT && strcmp(enc, kEnc[e]) != 0) ++e;
    if (e == SAFIR_ENC_COUNT) return false;
    p->enc = (uint8_t)e;
    p->heap = root == 'h';
    p->off[p->n++] = off;
    const char *s = line + used;
    for (; sscanf(s, " %llx%n", &off, &used) == 1; s += used) {
        if (p->n == SAFIR_PATH_MAX) return false;
        p->off[p->n++] = off;
    }
    p->proven = strncmp(s, " ok", 3) == 0;
    memcpy(tid, t, 17);
    memcpy(ver, v, strlen(v) + 1);
    return true;
}

/* ---- Is this string the line? ---- */

static bool has_pair(const uint32_t *s, size_t n, uint32_t a, uint32_t b) {
    for (size_t i = 0; i + 1 < n; ++i)
        if (s[i] == a && s[i + 1] == b) return true;
    return false;
}

/* Which pairs of the line's characters the string has. 0 when it is another text: at least half of
 * its own pairs must be the line's, and it must have five of them (a row of a longer line will do;
 * a file with the whole story in it will not). */
static uint64_t cover(const uint32_t *s, size_t m, const uint32_t *line, size_t n) {
    uint32_t t[READ_CHARS];
    size_t k = 0, pairs = 0, own = 0;
    for (size_t i = 0; i < m && k < READ_CHARS; ++i)
        if (s[i] > 0x20 && s[i] != 0x3000) t[k++] = s[i]; /* line breaks and indents are not on the OCR line */
    for (size_t i = 0; i + 1 < k; ++i) {
        if (!kana_or_kanji(t[i]) || !kana_or_kanji(t[i + 1])) continue;
        ++pairs;
        if (has_pair(line, n, t[i], t[i + 1])) ++own;
    }
    if (own < MIN_PAIRS || own * 2 < pairs) return 0;
    uint64_t mask = 0;
    for (size_t i = 0; i + 1 < n; ++i)
        if (kana_or_kanji(line[i]) && kana_or_kanji(line[i + 1]) && has_pair(t, k, line[i], line[i + 1])) mask |= 1ull << i;
    return mask;
}

bool safir_find_same(const uint32_t *a, size_t na, const uint32_t *b, size_t nb) {
    return cover(a, na, b, nb < SAFIR_FIND_LINE ? nb : SAFIR_FIND_LINE) != 0;
}

static unsigned bits(uint64_t v) {
    unsigned n = 0;
    for (; v; v &= v - 1) ++n;
    return n;
}

/* ---- The line's bytes ---- */

static size_t encode(SafirTextEnc enc, uint32_t c, uint8_t out[4]) {
    if (enc == SAFIR_ENC_UTF8) return safir_utf8_encode(c, (char *)out);
    if (enc == SAFIR_ENC_UTF32) {
        memcpy(out, &c, 4);
        return 4;
    }
    if (enc == SAFIR_ENC_UTF16) {
        const uint16_t u = (uint16_t)c;
        memcpy(out, &u, 2);
        return c < 0x10000 ? 2 : 0;
    }
    if (c < 0x80) {
        out[0] = (uint8_t)c;
        return 1;
    }
    for (unsigned lead = 0x81; lead <= 0xFC; ++lead) {
        if (lead == 0xA0) lead = 0xE0;
        for (unsigned trail = 0x40; trail <= 0xFC; ++trail)
            if (safir_sjis_pair((uint8_t)lead, (uint8_t)trail) == c) {
                out[0] = (uint8_t)lead;
                out[1] = (uint8_t)trail;
                return 2;
            }
    }
    return 0;
}

static uint32_t load32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint32_t hash16(uint32_t v) { return (v * 0x9E3779B1u) >> 16; }

/* The search looks at every 8th byte only, so each 4 bytes that can be there are in the table: every
 * phase of UTF-8 and Shift-JIS text, whole characters of the wide encodings (their text is aligned). */
static void prepare(SafirFind *f) {
    memset(f->filter, 0, sizeof(f->filter));
    memset(f->slot, 0, sizeof(f->slot));
    for (unsigned e = 0; e < SAFIR_ENC_COUNT; ++e) {
        size_t n = 0;
        for (unsigned i = 0; i < f->line_n; ++i) {
            f->at[e][i] = (uint16_t)n;
            n += encode((SafirTextEnc)e, f->line[i], f->bytes[e] + n);
        }
        f->at[e][f->line_n] = (uint16_t)n;
        const unsigned step = e == SAFIR_ENC_UTF32 ? 4 : e == SAFIR_ENC_UTF16 ? 2 : 1;
        unsigned pos = 0;
        for (unsigned b = 0; b + 4 <= n; b += step) {
            while (pos < f->line_n && f->at[e][pos] < b) ++pos;
            const uint32_t v = load32(f->bytes[e] + b), h = hash16(v);
            unsigned k = h & 1023;
            for (unsigned t = 0; t < 1024 && f->slot[k].used && f->slot[k].v != v; ++t) k = (k + 1) & 1023;
            if (f->slot[k].used) continue; /* the same bytes twice in a line: another place will do */
            f->slot[k].v = v;
            f->slot[k].enc = (uint8_t)e;
            f->slot[k].pos = (uint8_t)pos;
            f->slot[k].skip = (uint8_t)(f->at[e][pos] - b);
            f->slot[k].used = 1;
            f->filter[h >> 5] |= 1u << (h & 31);
        }
    }
}

static void add_hit(SafirFind *f, uint64_t addr, unsigned enc, unsigned pos, unsigned run) {
    addr -= f->at[enc][pos]; /* the same for each place in one copy */
    unsigned worst = 0;
    for (unsigned i = 0; i < f->nhit; ++i) {
        if (f->hit[i].addr == addr && f->hit[i].enc == enc) {
            if (run > f->hit[i].run) f->hit[i].run = (uint8_t)run;
            return;
        }
        if (f->hit[i].run < f->hit[worst].run) worst = i;
    }
    if (f->nhit < SAFIR_FIND_HITS) worst = f->nhit++;
    else if (f->hit[worst].run >= run) return;
    f->hit[worst].addr = addr;
    f->hit[worst].enc = (uint8_t)enc;
    f->hit[worst].run = (uint8_t)run;
    f->hit[worst].pos = (uint8_t)pos;
}

static void search_text(SafirFind *f, uint64_t base, const uint8_t *p, size_t len, size_t have) {
    for (size_t q = 0; q + 8 <= len; q += 8) {
        const uint32_t v = load32(p + q), h = hash16(v);
        if (!(f->filter[h >> 5] >> (h & 31) & 1)) continue;
        unsigned k = h & 1023;
        while (f->slot[k].used && f->slot[k].v != v) k = (k + 1) & 1023;
        if (!f->slot[k].used) continue;
        const unsigned e = f->slot[k].enc, pos = f->slot[k].pos;
        const size_t s = q + f->slot[k].skip;
        unsigned run = 0;
        while (pos + run < f->line_n) {
            const unsigned from = f->at[e][pos + run], n = f->at[e][pos + run + 1] - from, d = from - f->at[e][pos];
            if (n == 0 || s + d + n > have || memcmp(p + s + d, f->bytes[e] + from, n) != 0) break;
            ++run;
        }
        if (run >= 4) add_hit(f, base + s, e, pos, run);
    }
}

/* ---- Pointers ---- */

/* A path from the heap is good until the game closes. UTF-32 comes last: games keep their text in
 * UTF-16, UTF-8 or Shift-JIS, and in UTF-32 it is most often the renderer's work buffer, which moves
 * when a longer text comes. */
#define RANK_HEAP 0x40000000u
#define RANK_UTF32 0x80000000u

static void add_path(SafirFind *f, const SafirTextPath *p, uint32_t rank) {
    rank += (p->heap ? RANK_HEAP : 0) + (p->enc == SAFIR_ENC_UTF32 ? RANK_UTF32 : 0);
    unsigned at = f->npath;
    if (at == SAFIR_FIND_PATHS) {
        at = 0;
        for (unsigned i = 1; i < f->npath; ++i)
            if (f->path[i].rank > f->path[at].rank) at = i;
        if (f->path[at].rank <= rank) return;
    } else {
        f->npath++;
    }
    f->path[at].p = *p;
    f->path[at].rank = rank;
    f->path[at].cover = 0;
}

/* Far into the module's data is no variable but a big static block that the game divides up itself:
 * the text can be elsewhere in it at the next start. A pointer from the front part is worth a step. */
static uint32_t root_rank(uint64_t off) { return off >= 0x4000000 ? 0x6000 : 0; }

/* A pointer at `where` in the module leads to node `up`, `off` bytes before it. */
static void fixed_pointer(SafirFind *f, uint64_t where, unsigned up, unsigned off) {
    SafirTextPath p;
    memset(&p, 0, sizeof(p));
    p.off[p.n++] = where - f->module;
    uint32_t rank = 0;
    for (;;) {
        p.off[p.n++] = off;
        rank += 0x4000 + off; /* fewer steps first, then small distances */
        if (f->node[up].level == 0) break;
        off = f->node[up].off;
        up = f->node[up].up;
    }
    p.enc = f->node[up].enc;
    add_path(f, &p, rank + root_rank(p.off[0]));
}

typedef struct { unsigned first, n, level; uint64_t lo, hi; } Targets;

static void search_pointers(SafirFind *f, const Targets *t, uint64_t base, const uint8_t *p, size_t len, bool fixed) {
    for (size_t q = 0; q + 8 <= len; q += 8) {
        uint64_t v;
        memcpy(&v, p + q, 8);
        if (v - t->lo > t->hi - t->lo) continue;
        /* the nearest target at or after v */
        unsigned a = 0, b = t->n;
        while (a < b) {
            const unsigned m = (a + b) / 2;
            if (f->node[f->order[m]].addr < v) a = m + 1;
            else b = m;
        }
        /* An object can lead to more than one: each row of a line in its own buffer. */
        for (unsigned k = 0; k < MAX_WAYS && a < t->n; ++k, ++a) {
            const unsigned up = f->order[a];
            const uint64_t off = f->node[up].addr - v;
            if (off >= MAX_OFF) break;
            if (fixed) {
                fixed_pointer(f, base + q, up, (unsigned)off);
            } else if (t->level < SAFIR_PATH_MAX - 1 && f->nnode < SAFIR_FIND_NODES) {
                f->node[f->nnode].addr = base + q;
                f->node[f->nnode].up = (uint16_t)up;
                f->node[f->nnode].off = (uint16_t)off;
                f->node[f->nnode].level = (uint8_t)t->level;
                f->node[f->nnode++].enc = 0;
            }
        }
    }
}

/* One pass over the game's memory: for the text (t NULL), or for pointers. */
static bool pass(SafirFind *f, const Targets *t) {
    uint64_t cursor = 0;
    SafirFindRegion r;
    while (f->ops.region(f->ops.user, &cursor, &r)) {
        for (uint64_t at = 0; at < r.size; at += SAFIR_FIND_CHUNK) {
            const uint64_t left = r.size - at;
            const size_t len = left < SAFIR_FIND_CHUNK ? (size_t)left : SAFIR_FIND_CHUNK;
            const size_t extra = left - len < 256 ? (size_t)(left - len) : 256;
            const unsigned percent = f->total ? (unsigned)(f->done * 100 / f->total) : 0;
            if (!f->ops.going(f->ops.user, percent > 99 ? 99 : percent)) return false;
            f->done += len;
            if (f->ops.read(f->ops.user, r.addr + at, f->chunk, len + extra) != 0) continue;
            if (t) search_pointers(f, t, r.addr + at, f->chunk, len, r.fixed);
            else search_text(f, r.addr + at, f->chunk, len, len + extra);
        }
    }
    return true;
}

static bool in_fixed(const SafirFind *f, uint64_t addr) {
    uint64_t cursor = 0;
    SafirFindRegion r;
    while (f->ops.region(f->ops.user, &cursor, &r))
        if (addr >= r.addr && addr - r.addr < r.size) return r.fixed;
    return false;
}

/* Back from the first character to the start of its string. */
static uint64_t string_start(const SafirFind *f, uint64_t addr, unsigned enc) {
    uint8_t b[512];
    const size_t unit = enc == SAFIR_ENC_UTF32 ? 4 : enc == SAFIR_ENC_UTF16 ? 2 : 1;
    size_t have = 0;
    while (have + 64 <= sizeof(b) && f->ops.read(f->ops.user, addr - have - 64, b + sizeof(b) - have - 64, 64) == 0) have += 64;
    size_t back = 0;
    while (back + unit <= have) {
        uint32_t c = 0;
        memcpy(&c, b + sizeof(b) - back - unit, unit);
        if ((c < 0x20 && c != '\n' && c != '\r' && c != '\t') || c > 0x10FFFF) break;
        back += unit;
    }
    return back + unit > have ? addr : addr - back; /* no start in reach: from the line itself on */
}

/* A length in front of the text looks like its first character. Its size in bytes, or 0. */
static size_t length_field(const SafirFind *f, uint64_t start, unsigned enc) {
    uint8_t b[1024];
    const size_t unit = enc == SAFIR_ENC_UTF32 ? 4 : enc == SAFIR_ENC_UTF16 ? 2 : 1;
    size_t have = 0;
    while (have < sizeof(b) && f->ops.read(f->ops.user, start + have, b + have, 64) == 0) have += 64;
    uint32_t first = 0, c = 1;
    memcpy(&first, b, unit);
    size_t n = 0;
    for (; c && (n + 2) * unit <= have; n += c != 0) {
        c = 0;
        memcpy(&c, b + (n + 1) * unit, unit);
    }
    return !c && n && (first == n || first == n + 1 || first == n * unit || first == (n + 1) * unit) ? unit : 0;
}

/* The strings that hold the line right now become the first nodes. */
static void keep_strings(SafirFind *f) {
    f->nnode = f->copies = 0;
    for (unsigned i = 0; i < f->nhit && f->nnode < 64; ++i) {
        const unsigned enc = f->hit[i].enc;
        uint64_t start = string_start(f, f->hit[i].addr + f->at[enc][f->hit[i].pos], enc);
        start += length_field(f, start, enc);
        uint32_t s[READ_CHARS];
        const size_t n = safir_text_path_clean(s, safir_text_path_read(&f->ops, start, (SafirTextEnc)enc, s, READ_CHARS));
        if (!cover(s, n, f->line, f->line_n)) continue;
        bool twice = false;
        for (unsigned k = 0; k < f->nnode; ++k) twice |= f->node[k].addr == start;
        if (twice) continue;
        f->node[f->nnode].addr = start;
        f->node[f->nnode].level = 0;
        f->node[f->nnode].up = f->node[f->nnode].off = 0;
        f->node[f->nnode++].enc = (uint8_t)enc;
        f->copies++;
        if (!in_fixed(f, start)) continue;
        SafirTextPath p;
        memset(&p, 0, sizeof(p));
        p.enc = (uint8_t)enc;
        p.n = 1;
        p.off[0] = start - f->module;
        add_path(f, &p, root_rank(p.off[0]));
    }
}

/* Second choice, for games with no short way from the module (Unity): a pointer in the heap that leads
 * to the string. The text object that holds it stays while each line is a new string. Never the
 * string's own place: a longer line gets another one, and the old text stays there for good. */
static void heap_paths(SafirFind *f) {
    for (unsigned i = 0; i < f->nnode; ++i) {
        if (f->node[i].level != 1 || f->node[i].addr < f->heap) continue;
        SafirTextPath p;
        memset(&p, 0, sizeof(p));
        p.enc = f->node[f->node[i].up].enc;
        p.heap = 1;
        p.n = 2;
        p.off[0] = f->node[i].addr - f->heap;
        p.off[1] = f->node[i].off;
        add_path(f, &p, f->node[i].off);
    }
}

static const SafirFind *s_sorting; /* qsort has no context; one finder at a time */
static int by_address(const void *a, const void *b) {
    const uint64_t x = s_sorting->node[*(const uint16_t *)a].addr, y = s_sorting->node[*(const uint16_t *)b].addr;
    return x < y ? -1 : x > y;
}

static unsigned fixed_paths(const SafirFind *f) {
    unsigned n = 0;
    for (unsigned i = 0; i < f->npath; ++i) n += !f->path[i].p.heap;
    return n;
}

static SafirFindState search(SafirFind *f) {
    f->npath = f->nhit = f->checks = 0;
    f->rounds++;
    prepare(f);
    uint64_t cursor = 0;
    SafirFindRegion r;
    f->searched = 0;
    while (f->ops.region(f->ops.user, &cursor, &r)) f->searched += r.size;
    f->total = f->searched * SAFIR_PATH_MAX;
    f->done = 0;
    if (!pass(f, NULL)) return SAFIR_FIND_STOPPED;
    keep_strings(f);
    if (!f->nnode) return SAFIR_FIND_NO_TEXT;
    unsigned first = 0;
    for (unsigned level = 1; level < SAFIR_PATH_MAX && first < f->nnode && fixed_paths(f) < 12; ++level) {
        Targets t = { first, f->nnode - first, level, 0, 0 };
        for (unsigned i = 0; i < t.n; ++i) f->order[i] = (uint16_t)(first + i);
        s_sorting = f;
        qsort(f->order, t.n, sizeof(f->order[0]), by_address);
        t.lo = f->node[f->order[0]].addr - (MAX_OFF - 1);
        t.hi = f->node[f->order[t.n - 1]].addr;
        first = f->nnode;
        if (!pass(f, &t)) return SAFIR_FIND_STOPPED;
    }
    heap_paths(f);
    return f->npath ? SAFIR_FIND_NEXT_LINE : SAFIR_FIND_NO_PATH;
}

/* Keeps the paths that lead to the line on the screen. */
static void check(SafirFind *f) {
    unsigned w = 0;
    for (unsigned i = 0; i < f->npath; ++i) {
        uint64_t addr;
        uint32_t s[READ_CHARS];
        if (!safir_text_path_resolve(&f->ops, &f->path[i].p, f->module, f->heap, &addr)) continue;
        const size_t n = safir_text_path_clean(s, safir_text_path_read(&f->ops, addr, (SafirTextEnc)f->path[i].p.enc, s, READ_CHARS));
        const uint64_t c = cover(s, n, f->line, f->line_n);
        if (!c) continue;
        f->path[w] = f->path[i];
        f->path[w++].cover = c;
    }
    f->npath = w;
}

/* The path that shows most of the line, the better one of equals; then those that add rows to it. */
static void choose(SafirFind *f) {
    uint64_t have = 0, starts[SAFIR_FIND_MAX_FOUND];
    f->nfound = 0;
    while (f->nfound < SAFIR_FIND_MAX_FOUND) {
        unsigned best = 0, best_new = 0;
        for (unsigned i = 0; i < f->npath; ++i) {
            const unsigned fresh = bits(f->path[i].cover & ~have);
            /* a pair more or less is OCR noise: then the fixed, short path counts */
            if (fresh > best_new + 1 || (fresh + 1 >= best_new && fresh && f->path[i].rank < f->path[best].rank)) {
                best = i;
                best_new = fresh;
            }
        }
        if (best_new < 4 && f->nfound) break;
        if (!best_new) break;
        have |= f->path[best].cover;
        /* rows in the order they are read */
        const uint64_t first = f->path[best].cover & (~f->path[best].cover + 1);
        unsigned at = f->nfound++;
        for (; at > 0 && first < starts[at - 1]; --at) {
            f->found[at] = f->found[at - 1];
            starts[at] = starts[at - 1];
        }
        f->found[at] = f->path[best].p;
        starts[at] = first;
    }
}

void safir_find_begin(SafirFind *f, const SafirFindOps *ops, uint64_t module, uint64_t heap) {
    memset(f, 0, offsetof(SafirFind, chunk));
    f->ops = *ops;
    f->module = module;
    f->heap = heap;
}

bool safir_find_seed(SafirFind *f, const SafirTextPath *p) {
    if (f->nseed == SAFIR_FIND_SEEDS || p->heap || p->enc >= SAFIR_ENC_COUNT || p->n < 1 || p->n > SAFIR_PATH_MAX ||
        p->off[0] > MAX_MODULE) return false;
    for (unsigned i = 1; i < p->n; ++i)
        if (p->off[i] >= MAX_OFF) return false;
    f->seed[f->nseed++] = *p;
    return true;
}

void safir_find_unseed(SafirFind *f) {
    f->nseed = f->npath = 0;
}

unsigned safir_find_keep(const SafirFind *f, SafirTextPath *out, unsigned cap) {
    unsigned n = 0;
    for (; n < f->nfound && n < cap; ++n) {
        if (f->found[n].heap) return 0;
        out[n] = f->found[n];
    }
    while (n < cap) { /* the next best that is not there yet */
        const SafirTextPath *next = NULL;
        uint32_t rank = ~0u;
        for (unsigned i = 0; i < f->npath; ++i) {
            const SafirTextPath *p = &f->path[i].p;
            if (p->heap || f->path[i].rank >= rank) continue;
            bool there = false;
            for (unsigned k = 0; k < n && !there; ++k)
                there = out[k].enc == p->enc && out[k].n == p->n && memcmp(out[k].off, p->off, p->n * sizeof(p->off[0])) == 0;
            if (there) continue;
            next = p;
            rank = f->path[i].rank;
        }
        if (!next) break;
        out[n++] = *next;
    }
    return n;
}

/* A line that no path follows proves little (a menu, a name): only the row of good lines starts again. */
static SafirFindState check_seeds(SafirFind *f) {
    f->npath = f->checks = 0;
    for (unsigned i = 0; i < f->nseed; ++i) {
        f->path[f->npath].p = f->seed[i];
        f->path[f->npath].rank = (uint32_t)i;
        ++f->npath;
    }
    check(f);
    unsigned w = 0;
    for (unsigned i = 0, k = 0; i < f->nseed; ++i) {
        const bool follows = k < f->npath && f->path[k].rank == i;
        f->followed[i] = follows ? (uint8_t)(f->followed[i] + 1) : 0;
        if (f->followed[i] > f->checks) f->checks = f->followed[i];
        if (follows && f->followed[i] >= SAFIR_FIND_SEED_LINES) f->path[w++] = f->path[k];
        k += follows;
    }
    f->npath = w;
    if (w) choose(f);
    if (w && f->nfound) {
        for (unsigned i = 0; i < f->nfound; ++i) f->found[i].proven = 1;
        return SAFIR_FIND_FOUND;
    }
    f->npath = 0;
    return ++f->tries < SAFIR_FIND_SEED_TRIES ? SAFIR_FIND_NEXT_LINE : SAFIR_FIND_NO_PATH;
}

SafirFindState safir_find_line(SafirFind *f, const uint32_t *cps, size_t n) {
    uint32_t line[SAFIR_FIND_LINE];
    unsigned k = 0, pairs = 0;
    for (size_t i = 0; i < n && k < SAFIR_FIND_LINE; ++i)
        if (cps[i] > 0x20 && cps[i] != 0x3000) {
            pairs += k && kana_or_kanji(line[k - 1]) && kana_or_kanji(cps[i]);
            line[k++] = cps[i];
        }
    if (pairs < MIN_PAIRS + 2) return SAFIR_FIND_SHORT; /* a reading error costs two */
    if ((f->npath || f->nseed) && f->line_n && cover(line, k, f->line, f->line_n)) return SAFIR_FIND_SAME;
    memcpy(f->line, line, k * sizeof(line[0]));
    f->line_n = k;
    if (f->nseed) return check_seeds(f);
    if (!f->npath) return search(f);
    check(f);
    if (!f->npath) return search(f);
    if (++f->checks < SAFIR_FIND_CHECKS) return SAFIR_FIND_NEXT_LINE;
    choose(f);
    if (f->nfound) return SAFIR_FIND_FOUND;
    f->npath = 0; /* too little of the line: start again with the next one */
    return SAFIR_FIND_NO_PATH;
}
