/*
 * core/anki/safir_anki.c
 *
 * AnkiConnect cards and requests (see include/safir_anki.h), byte for byte the output of
 * vnreader's anki.cpp: html() escaping, escape_into() JSON strings, split_senses() numbering.
 */
#include "safir_anki.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    char *p;
    size_t cap, len;
    bool full;
} Buf;

static void buf_init(Buf *b, char *p, size_t cap) {
    b->p = p;
    b->cap = cap;
    b->len = 0;
    b->full = cap == 0;
    if (cap) p[0] = '\0';
}

static void put_n(Buf *b, const char *s, size_t n) {
    if (b->full) return;
    if (b->len + n + 1 > b->cap) {
        b->full = true;
        return;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void put(Buf *b, const char *s) { put_n(b, s, strlen(s)); }

/* vnreader html(): & < > " escaped, newline -> <br>. */
static void put_html_n(Buf *b, const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        switch (s[i]) {
        case '&': put(b, "&amp;"); break;
        case '<': put(b, "&lt;"); break;
        case '>': put(b, "&gt;"); break;
        case '"': put(b, "&quot;"); break;
        case '\n': put(b, "<br>"); break;
        default: put_n(b, &s[i], 1);
        }
    }
}

static void put_html(Buf *b, const char *s) { put_html_n(b, s, strlen(s)); }

static size_t utf8_enc(uint32_t cp, char out[4]) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static void put_html_cps(Buf *b, const uint32_t *cps, size_t from, size_t to) {
    char u[4];
    for (size_t i = from; i < to; ++i) {
        const size_t n = utf8_enc(cps[i], u);
        put_html_n(b, u, n);
    }
}

/* vnreader escape_into(): a JSON string; " and \ escaped, control characters -> space. */
static void put_json(Buf *b, const char *s) {
    put(b, "\"");
    for (; *s; ++s) {
        if (*s == '"' || *s == '\\') {
            put(b, "\\");
            put_n(b, s, 1);
        } else if ((unsigned char)*s < 0x20) {
            put(b, " ");
        } else {
            put_n(b, s, 1);
        }
    }
    put(b, "\"");
}

static void field(Buf *b, const char *name, const char *value) {
    put_json(b, name);
    put(b, ":");
    put_json(b, value);
}

void safir_anki_settings_default(SafirAnkiSettings *s) {
    memset(s, 0, sizeof(*s));
    snprintf(s->deck, sizeof(s->deck), "Safir");
    snprintf(s->model, sizeof(s->model), "Basic");
    snprintf(s->front, sizeof(s->front), "Front");
    snprintf(s->back, sizeof(s->back), "Back");
}

static bool is_digit(char c) { return c >= '0' && c <= '9'; }

/* Length of a leading "N) " (vnreader strip_number), or 0. */
static size_t number_prefix(const char *s, size_t n) {
    size_t j = 0;
    while (j < n && is_digit(s[j])) ++j;
    return (j > 0 && j + 1 < n && s[j] == ')' && s[j + 1] == ' ') ? j + 2 : 0;
}

bool safir_anki_card(const char *headword, const char *reading, const char *gloss, const uint32_t *line,
                     size_t line_len, size_t start, size_t matched, const char *source, char *front,
                     size_t front_cap, char *back, size_t back_cap) {
    Buf f, b;
    buf_init(&f, front, front_cap);
    buf_init(&b, back, back_cap);
    put_html(&f, headword ? headword : "");
    if (reading && reading[0] && strcmp(reading, headword ? headword : "") != 0) {
        put_html(&b, reading);
        put(&b, "<br>");
    }

    /* Senses: the glossary is split before every " N) " (vnreader senses()). */
    const char *g = gloss ? gloss : "";
    const size_t gn = strlen(g);
    size_t cuts[64], nc = 0, begin = 0;
    cuts[nc++] = 0;
    for (size_t i = 1; i + 2 < gn && nc < 63; ++i) {
        if (g[i - 1] != ' ' || !(g[i] >= '1' && g[i] <= '9')) continue;
        size_t j = i;
        while (j < gn && is_digit(g[j])) ++j;
        if (j + 1 < gn && g[j] == ')' && g[j + 1] == ' ') cuts[nc++] = i;
    }
    for (size_t k = 0; k < nc; ++k) {
        begin = cuts[k];
        size_t end = k + 1 < nc ? cuts[k + 1] - 1 : gn; /* the space before " N) " is dropped */
        const size_t skip = number_prefix(g + begin, end - begin);
        if (nc > 1) {
            char num[16];
            snprintf(num, sizeof(num), "%u. ", (unsigned)(k + 1));
            put(&b, num);
        }
        /* "; " between glosses -> " | " (vnreader senses()) */
        const char *t = g + begin + skip, *te = g + end;
        while (t < te) {
            const char *semi = t;
            while (semi + 1 < te && !(semi[0] == ';' && semi[1] == ' ')) ++semi;
            if (semi + 1 >= te) {
                put_html_n(&b, t, (size_t)(te - t));
                break;
            }
            put_html_n(&b, t, (size_t)(semi - t));
            put(&b, " | ");
            t = semi + 2;
        }
        put(&b, "<br>");
    }

    if (line && line_len > 0 && start < line_len) {
        size_t end = start + (matched > 0 ? matched : 1);
        if (end > line_len) end = line_len;
        put(&b, "<br>");
        put_html_cps(&b, line, 0, start);
        put(&b, "<b>");
        put_html_cps(&b, line, start, end);
        put(&b, "</b>");
        put_html_cps(&b, line, end, line_len);
    }
    if (source && source[0]) {
        put(&b, "<br><small>");
        put_html(&b, source);
        put(&b, "</small>");
    }
    return !f.full && !b.full;
}

size_t safir_anki_add_note_request(const SafirAnkiSettings *s, const char *front, const char *back, char *out,
                                   size_t cap) {
    Buf r;
    buf_init(&r, out, cap);
    put(&r, "{\"action\":\"multi\",\"version\":6,");
    if (s->key[0]) {
        field(&r, "key", s->key);
        put(&r, ",");
    }
    put(&r, "\"params\":{\"actions\":[{\"action\":\"createDeck\",\"version\":6,\"params\":{");
    field(&r, "deck", s->deck);
    put(&r, "}},{\"action\":\"addNote\",\"version\":6,\"params\":{\"note\":{");
    field(&r, "deckName", s->deck);
    put(&r, ",");
    field(&r, "modelName", s->model);
    put(&r, ",\"fields\":{");
    field(&r, s->front, front);
    put(&r, ",");
    field(&r, s->back, back);
    put(&r, "},\"options\":{\"allowDuplicate\":false,\"duplicateScope\":\"deck\"},\"tags\":[\"safir\"]}}}]}}");
    return r.full ? 0 : r.len;
}

const char *safir_anki_version_request(void) { return "{\"action\":\"version\",\"version\":6}"; }

size_t safir_anki_http_post(const char *host, uint16_t port, const char *body, char *out, size_t cap) {
    const size_t n = strlen(body);
    const int w = snprintf(out, cap,
                           "POST / HTTP/1.1\r\nHost: %s:%u\r\nContent-Type: application/json\r\n"
                           "Content-Length: %u\r\nConnection: close\r\n\r\n",
                           host, (unsigned)port, (unsigned)n);
    if (w < 0 || (size_t)w + n + 1 > cap) return 0;
    memcpy(out + w, body, n + 1);
    return (size_t)w + n;
}

int safir_anki_http_status(const char *resp, size_t len, const char **body, size_t *body_len) {
    if (body) *body = resp + len;
    if (body_len) *body_len = 0;
    if (len < 12 || memcmp(resp, "HTTP/1.", 7) != 0) return 0;
    const char *sp = memchr(resp, ' ', len);
    if (!sp || (size_t)(sp - resp) + 4 > len) return 0;
    int code = 0;
    for (int i = 1; i <= 3; ++i) {
        if (!is_digit(sp[i])) return 0;
        code = code * 10 + (sp[i] - '0');
    }
    for (size_t i = 0; i + 3 < len; ++i) {
        if (resp[i] == '\r' && resp[i + 1] == '\n' && resp[i + 2] == '\r' && resp[i + 3] == '\n') {
            if (body) *body = resp + i + 4;
            if (body_len) *body_len = len - (i + 4);
            break;
        }
    }
    return code;
}

/* The values of every "error" key, in order: string (decoded into errs[k]) or null (""). */
static size_t error_values(const char *s, size_t n, char errs[][160], bool is_null[], size_t max) {
    size_t k = 0;
    for (size_t i = 0; i + 7 <= n && k < max; ++i) {
        if (memcmp(s + i, "\"error\"", 7) != 0) continue;
        size_t j = i + 7;
        while (j < n && (s[j] == ' ' || s[j] == ':')) ++j;
        errs[k][0] = '\0';
        is_null[k] = true;
        if (j < n && s[j] == '"') {
            size_t o = 0;
            for (++j; j < n && s[j] != '"'; ++j) {
                char c = s[j];
                if (c == '\\' && j + 1 < n) c = s[++j];
                if (o + 1 < 160) errs[k][o++] = c;
            }
            errs[k][o] = '\0';
            is_null[k] = o == 0;
        }
        ++k;
        i = j;
    }
    return k;
}

static bool is_json_object(const char *s, size_t n) {
    size_t a = 0;
    while (a < n && (s[a] == ' ' || s[a] == '\r' || s[a] == '\n' || s[a] == '\t')) ++a;
    while (n > a && (s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == '\t')) --n;
    return n > a + 1 && s[a] == '{' && s[n - 1] == '}';
}

const char *safir_anki_reply_message(int status, const char *body, size_t len, char *msg, size_t cap) {
    if (status == 0) {
        snprintf(msg, cap, "Anki not reachable (is it open?)");
        return msg;
    }
    if (status != 200 || !is_json_object(body, len)) {
        snprintf(msg, cap, "Anki: HTTP %d", status);
        return msg;
    }
    /* multi reply: {"result":[{..createDeck..,"error":x},{..addNote..,"error":y}],"error":z}.
     * The top-level error is the last one, the addNote error the one before it. */
    static char errs[8][160];
    static bool nul[8];
    const size_t k = error_values(body, len, errs, nul, 8);
    const char *error = "";
    if (k >= 1 && !nul[k - 1]) error = errs[k - 1];
    else if (k >= 2 && !nul[k - 2]) error = errs[k - 2];
    if (!error[0]) snprintf(msg, cap, "Added to Anki");
    else if (strstr(error, "duplicate")) snprintf(msg, cap, "Already in Anki");
    else snprintf(msg, cap, "Anki: %s", error);
    return msg;
}

int safir_anki_version_of(int status, const char *body, size_t len) {
    if (status != 200 || !is_json_object(body, len)) return -1;
    for (size_t i = 0; i + 8 <= len; ++i) {
        if (memcmp(body + i, "\"result\"", 8) != 0) continue;
        size_t j = i + 8;
        while (j < len && (body[j] == ' ' || body[j] == ':')) ++j;
        if (j < len && is_digit(body[j])) {
            int v = 0;
            while (j < len && is_digit(body[j])) v = v * 10 + (body[j++] - '0');
            return v;
        }
        break;
    }
    static char errs[2][160];
    static bool nul[2];
    const size_t k = error_values(body, len, errs, nul, 2);
    return (k >= 1 && !nul[k - 1]) ? -2 : -1;
}

size_t safir_anki_list_request(const SafirAnkiSettings *s, const char *action, const char *model, char *out,
                               size_t cap) {
    Buf r;
    buf_init(&r, out, cap);
    put(&r, "{");
    field(&r, "action", action);
    put(&r, ",\"version\":6");
    if (s && s->key[0]) {
        put(&r, ",");
        field(&r, "key", s->key);
    }
    if (model) {
        put(&r, ",\"params\":{");
        field(&r, "modelName", model);
        put(&r, "}");
    }
    put(&r, "}");
    return r.full ? 0 : r.len;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Four hex digits at s (n bytes left), or -1. */
static long hex4(const char *s, size_t n) {
    if (n < 4) return -1;
    long v = 0;
    for (int i = 0; i < 4; ++i) {
        const int h = hex_val(s[i]);
        if (h < 0) return -1;
        v = v * 16 + h;
    }
    return v;
}

int safir_anki_parse_names(int status, const char *body, size_t len, char (*names)[64], int max) {
    if (status != 200 || !body) return -1;
    static const char kKey[] = "\"result\"";
    const char *p = NULL;
    for (size_t i = 0; i + sizeof(kKey) - 1 <= len; ++i)
        if (memcmp(body + i, kKey, sizeof(kKey) - 1) == 0) { p = body + i + sizeof(kKey) - 1; break; }
    if (!p) return -1;
    const char *end = body + len;
    while (p < end && (*p == ' ' || *p == ':' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    if (p >= end || *p != '[') return -1; /* null: an error reply */
    ++p;
    int count = 0;
    for (;;) {
        while (p < end && (*p == ' ' || *p == ',' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
        if (p >= end) return -1;
        if (*p == ']') return count;
        if (*p != '"') return -1;
        ++p;
        char tmp[64];
        size_t k = 0;
        bool fits = true;
        while (p < end && *p != '"') {
            char enc[4];
            size_t m = 1;
            enc[0] = *p;
            if (*p == '\\') {
                if (p + 1 >= end) return -1;
                const char e = p[1];
                p += 2;
                switch (e) {
                case 'n': enc[0] = '\n'; break;
                case 't': enc[0] = '\t'; break;
                case 'r': enc[0] = '\r'; break;
                case 'b': enc[0] = '\b'; break;
                case 'f': enc[0] = '\f'; break;
                case 'u': {
                    long cp = hex4(p, (size_t)(end - p));
                    if (cp < 0) return -1;
                    p += 4;
                    if (cp >= 0xD800 && cp < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                        const long lo = hex4(p + 2, (size_t)(end - p - 2));
                        if (lo >= 0xDC00 && lo < 0xE000) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            p += 6;
                        }
                    }
                    m = utf8_enc((uint32_t)cp, enc);
                    break;
                }
                default: enc[0] = e; break; /* quote, backslash, slash */
                }
            } else {
                ++p;
            }
            if (k + m < sizeof(tmp)) {
                memcpy(tmp + k, enc, m);
                k += m;
            } else {
                fits = false; /* longer than a name slot: left out, never cut */
            }
        }
        if (p >= end) return -1;
        ++p; /* closing quote */
        tmp[k] = '\0';
        if (fits && count < max) memcpy(names[count++], tmp, k + 1);
    }
}
