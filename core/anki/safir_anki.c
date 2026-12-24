/*
 * core/anki/safir_anki.c
 *
 * AnkiConnect cards and requests (see include/safir_anki.h). The Basic card is byte for byte the
 * output of vnreader's anki.cpp: html() escaping, escape_into() JSON strings, split_senses() numbering.
 */
#include "safir_anki.h"
#include "safir_text.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    char *p;
    size_t cap, len;
    bool full;
    bool json; /* inside a JSON string */
} Buf;

static void buf_init(Buf *b, char *p, size_t cap) {
    b->p = p;
    b->cap = cap;
    b->len = 0;
    b->json = false;
    b->full = cap == 0;
    if (cap) p[0] = '\0';
}

static void put_raw(Buf *b, const char *s, size_t n) {
    if (b->full) return;
    if (b->len + n + 1 > b->cap) {
        b->full = true;
        return;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

/* In a JSON string (vnreader escape_into()): " and \ escaped, control characters -> space. */
static void put_n(Buf *b, const char *s, size_t n) {
    if (!b->json) {
        put_raw(b, s, n);
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        if (s[i] == '"' || s[i] == '\\') put_raw(b, "\\", 1);
        put_raw(b, (unsigned char)s[i] < 0x20 ? " " : &s[i], 1);
    }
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

static void open_string(Buf *b) {
    put_raw(b, "\"", 1);
    b->json = true;
}
static void close_string(Buf *b) {
    b->json = false;
    put_raw(b, "\"", 1);
}

static void put_json(Buf *b, const char *s) {
    open_string(b);
    put(b, s);
    close_string(b);
}

static void open_field(Buf *b, const char *name) {
    put_json(b, name);
    put(b, ":");
    open_string(b);
}

static void field(Buf *b, const char *name, const char *value) {
    open_field(b, name);
    put(b, value);
    close_string(b);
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

bool safir_anki_fields_are_lapis(const char (*fields)[64], int n) {
    static const char *const kNeeded[] = { SAFIR_LAPIS_WORD, SAFIR_LAPIS_ANSWER, "Sentence", "Picture" };
    for (size_t k = 0; k < sizeof(kNeeded) / sizeof(kNeeded[0]); ++k) {
        bool found = false;
        for (int i = 0; i < n && !found; ++i) found = strcmp(fields[i], kNeeded[k]) == 0;
        if (!found) return false;
    }
    return true;
}

bool safir_anki_is_lapis(const SafirAnkiSettings *s) {
    return strcmp(s->front, SAFIR_LAPIS_WORD) == 0 && strcmp(s->back, SAFIR_LAPIS_ANSWER) == 0;
}

static const char *text(const char *s) { return s ? s : ""; }

/* The glossary's senses: it is split before every " N) " (vnreader senses()). */
typedef struct { const char *p; size_t n; } Sense;
#define MAX_SENSES 64
static size_t split_senses(const char *g, Sense out[MAX_SENSES]) {
    const size_t gn = strlen(g);
    size_t nc = 0, begin = 0;
    for (size_t i = 1; i <= gn; ++i) {
        bool cut = i == gn;
        if (!cut && nc + 1 < MAX_SENSES && i + 2 < gn && g[i - 1] == ' ' && g[i] >= '1' && g[i] <= '9') {
            size_t j = i;
            while (j < gn && is_digit(g[j])) ++j;
            cut = j + 1 < gn && g[j] == ')' && g[j + 1] == ' ';
        }
        if (!cut) continue;
        const size_t end = i == gn ? gn : i - 1; /* the space before " N) " is dropped */
        const size_t skip = number_prefix(g + begin, end - begin);
        out[nc].p = g + begin + skip;
        out[nc++].n = end - begin - skip;
        begin = i;
    }
    if (!nc) out[nc++] = (Sense){ g, 0 };
    return nc;
}

/* The line with the word in bold. */
static bool put_sentence(Buf *b, const SafirAnkiNote *note) {
    const char *s = text(note->sentence);
    const size_t n = strlen(s);
    if (note->at >= n) return false;
    const size_t end = note->len < n - note->at ? note->at + note->len : n;
    put_html_n(b, s, note->at);
    put(b, "<b>");
    put_html_n(b, s + note->at, end - note->at);
    put(b, "</b>");
    put_html(b, s + end);
    return true;
}

static void put_basic_answer(Buf *b, const SafirAnkiNote *note) {
    if (text(note->reading)[0] && strcmp(note->reading, text(note->word)) != 0) {
        put_html(b, note->reading);
        put(b, "<br>");
    }
    Sense sense[MAX_SENSES];
    const size_t count = split_senses(text(note->gloss), sense);
    for (size_t k = 0; k < count; ++k) {
        if (count > 1) {
            char num[16];
            snprintf(num, sizeof(num), "%u. ", (unsigned)(k + 1));
            put(b, num);
        }
        /* "; " between glosses -> " | " (vnreader senses()) */
        const char *t = sense[k].p, *te = t + sense[k].n;
        while (t < te) {
            const char *semi = t;
            while (semi + 1 < te && !(semi[0] == ';' && semi[1] == ' ')) ++semi;
            if (semi + 1 >= te) {
                put_html_n(b, t, (size_t)(te - t));
                break;
            }
            put_html_n(b, t, (size_t)(semi - t));
            put(b, " | ");
            t = semi + 2;
        }
        put(b, "<br>");
    }
    if (text(note->sentence)[0]) {
        put(b, "<br>");
        put_sentence(b, note);
    }
    if (text(note->source)[0]) {
        put(b, "<br><small>");
        put_html(b, note->source);
        put(b, "</small>");
    }
}

/* ---- Furigana ---- */
#define FURI_MAX 32

/* One character of valid UTF-8 (the dictionary's own strings). */
static uint32_t utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    const int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (more) c &= 0x3Fu >> more;
    for (int i = 0; i < more && (*p & 0xC0) == 0x80; ++i) c = c << 6 | (*p++ & 0x3Fu);
    *s = (const char *)p;
    return c;
}

static size_t decode(const char *s, uint32_t out[FURI_MAX]) {
    size_t n = 0;
    while (*s) {
        if (n == FURI_MAX) return 0;
        out[n++] = utf8_next(&s);
    }
    return n;
}

static uint32_t hira(uint32_t c) { return c >= 0x30A1 && c <= 0x30F6 ? c - 0x60 : c; }
static bool is_kana(uint32_t c) { return (c >= 0x3041 && c <= 0x3096) || (c >= 0x30A1 && c <= 0x30FC && c != 0x30FB); }

typedef struct {
    uint32_t w[FURI_MAX], r[FURI_MAX];
    size_t wn, rn;
    uint8_t end[FURI_MAX], best[FURI_MAX]; /* by a kanji run's first character: where its reading ends */
    unsigned found, steps;
} Furi;

/* Every way to share out the reading: kana must match, a run of other characters takes one or more. */
static void furi_match(Furi *f, size_t i, size_t j) {
    if (f->found > 1 || ++f->steps > 4000) return;
    while (i < f->wn && is_kana(f->w[i])) {
        if (j >= f->rn || hira(f->w[i]) != hira(f->r[j])) return;
        ++i, ++j;
    }
    if (i == f->wn) {
        if (j == f->rn && !f->found++) memcpy(f->best, f->end, sizeof(f->best));
        return;
    }
    size_t next = i;
    while (next < f->wn && !is_kana(f->w[next])) ++next;
    for (size_t e = j + 1; e <= f->rn; ++e) {
        f->end[i] = (uint8_t)e;
        furi_match(f, next, e);
    }
}

static void put_cps(Buf *b, const uint32_t *cps, size_t from, size_t to) {
    char u[4];
    for (size_t i = from; i < to; ++i) put_html_n(b, u, safir_utf8_encode(cps[i], u));
}

/* Anki's furigana: "取[と]り 引[ひ]き". When the reading can be shared out in more than one way, or
 * in none, it stands over the whole word. */
static void put_furigana(Buf *b, const char *word, const char *reading) {
    Furi f;
    memset(&f, 0, sizeof(f));
    f.wn = decode(word, f.w);
    f.rn = decode(reading, f.r);
    bool kana = true;
    for (size_t i = 0; i < f.wn; ++i) kana &= is_kana(f.w[i]);
    if (!reading[0] || (f.wn && kana)) {
        put_html(b, word);
        return;
    }
    if (f.wn && f.rn) furi_match(&f, 0, 0);
    if (f.found != 1 || f.steps > 4000) {
        put_html(b, word);
        put(b, "[");
        put_html(b, reading);
        put(b, "]");
        return;
    }
    for (size_t i = 0, j = 0; i < f.wn;) {
        size_t next = i;
        const bool run = !is_kana(f.w[i]);
        while (next < f.wn && !is_kana(f.w[next]) == run) ++next;
        if (run && i) put(b, " "); /* Anki takes the characters back to a space as the base */
        put_cps(b, f.w, i, next);
        if (run) {
            put(b, "[");
            put_cps(b, f.r, j, f.best[i]);
            put(b, "]");
            j = f.best[i];
        } else {
            j += next - i;
        }
        i = next;
    }
}

/* The parts as Yomitan's Lapis set-up fills them in. The other fields stay empty: with every
 * "Is...Card" empty it is a plain word card, and Lapis finds the pitch category itself. */
static void put_lapis_fields(Buf *b, const SafirAnkiNote *note) {
    const char *word = text(note->word), *reading = text(note->reading);
    open_field(b, SAFIR_LAPIS_WORD);
    put_html(b, word);
    close_string(b);
    put(b, ",");
    open_field(b, "ExpressionFurigana");
    put_furigana(b, word, reading);
    close_string(b);
    put(b, ",");
    open_field(b, "ExpressionReading");
    put_html(b, reading[0] ? reading : word);
    close_string(b);
    put(b, ",");
    open_field(b, SAFIR_LAPIS_ANSWER);
    Sense sense[MAX_SENSES];
    const size_t count = split_senses(text(note->gloss), sense);
    if (count > 1) put(b, "<ol>");
    for (size_t k = 0; k < count; ++k) {
        if (count > 1) put(b, "<li>");
        put_html_n(b, sense[k].p, sense[k].n);
        if (count > 1) put(b, "</li>");
    }
    if (count > 1) put(b, "</ol>");
    close_string(b);
    put(b, ",");
    open_field(b, "Sentence");
    put_sentence(b, note);
    close_string(b);
    put(b, ",");
    open_field(b, "PitchPosition");
    const char *pitch = text(note->pitch);
    if (strspn(pitch, "0123456789,") == strlen(pitch)) /* not a high/low pattern */
        for (; *pitch; ++pitch) put(b, *pitch == ',' ? ", " : (char[2]){ *pitch, 0 });
    close_string(b);
    put(b, ",");
    open_field(b, "MiscInfo");
    put_html(b, text(note->source));
    close_string(b);
}

/* Every action in a "multi" call needs the key, not only the call itself. */
static void open_action(Buf *b, const SafirAnkiSettings *s, const char *action) {
    put(b, "{");
    field(b, "action", action);
    put(b, ",\"version\":6,");
    if (s->key[0]) {
        field(b, "key", s->key);
        put(b, ",");
    }
    put(b, "\"params\":{");
}

size_t safir_anki_add_note_request(const SafirAnkiSettings *s, const SafirAnkiNote *note, char *out, size_t cap,
                                   size_t *split) {
    Buf r;
    buf_init(&r, out, cap);
    *split = 0;
    open_action(&r, s, "multi");
    put(&r, "\"actions\":[");
    open_action(&r, s, "createDeck");
    field(&r, "deck", s->deck);
    put(&r, "}},");
    open_action(&r, s, "addNote");
    put(&r, "\"note\":{");
    field(&r, "deckName", s->deck);
    put(&r, ",");
    field(&r, "modelName", s->model);
    put(&r, ",\"fields\":{");
    const bool lapis = safir_anki_is_lapis(s);
    if (lapis) {
        put_lapis_fields(&r, note);
    } else {
        open_field(&r, s->front);
        put_html(&r, text(note->word));
        close_string(&r);
        put(&r, ",");
        open_field(&r, s->back);
        put_basic_answer(&r, note);
        close_string(&r);
    }
    put(&r, "},\"options\":{\"allowDuplicate\":false,\"duplicateScope\":\"deck\"},\"tags\":[\"safir\"]");
    if (lapis && text(note->picture)[0]) { /* AnkiConnect writes the <img> into the field itself */
        put(&r, ",\"picture\":[{");
        field(&r, "filename", note->picture);
        put(&r, ",\"fields\":[\"Picture\"],\"data\":\"");
        *split = r.len;
        put(&r, "\"}]");
    }
    put(&r, "}}}]}}");
    return r.full ? 0 : r.len;
}

/* ---- Cards that wait: "name<tab>value" lines ---- */
#define CARD_MAGIC "safir-card 1"

static void put_line(Buf *b, const char *name, const char *value) {
    if (!text(value)[0]) return;
    put(b, name);
    put(b, "\t");
    for (const char *p = value; *p; ++p) {
        if (*p == '\n') put(b, "\\n");
        else if (*p == '\\') put(b, "\\\\");
        else if (*p != '\r') put_n(b, p, 1);
    }
    put(b, "\n");
}

size_t safir_anki_note_write(const SafirAnkiNote *note, char *out, size_t cap) {
    Buf b;
    char num[32];
    buf_init(&b, out, cap);
    put(&b, CARD_MAGIC "\n");
    put_line(&b, "word", note->word);
    put_line(&b, "reading", note->reading);
    put_line(&b, "gloss", note->gloss);
    put_line(&b, "pitch", note->pitch);
    if (text(note->sentence)[0]) {
        put_line(&b, "sentence", note->sentence);
        snprintf(num, sizeof(num), "%u %u", (unsigned)note->at, (unsigned)note->len);
        put_line(&b, "at", num);
    }
    put_line(&b, "source", note->source);
    put_line(&b, "picture", note->picture);
    return b.full ? 0 : b.len;
}

bool safir_anki_note_read(char *t, SafirAnkiNote *note) {
    memset(note, 0, sizeof(*note));
    const size_t magic = strlen(CARD_MAGIC);
    if (strncmp(t, CARD_MAGIC "\n", magic + 1) != 0) return false;
    const struct { const char *name, **to; } kTo[] = {
        { "word", &note->word },         { "reading", &note->reading }, { "gloss", &note->gloss },
        { "pitch", &note->pitch },       { "sentence", &note->sentence }, { "source", &note->source },
        { "picture", &note->picture },
    };
    for (char *p = t + magic + 1; *p;) {
        char *end = p + strcspn(p, "\n"), *next = *end ? end + 1 : end;
        *end = '\0';
        char *value = strchr(p, '\t');
        if (value) {
            *value++ = '\0';
            char *w = value;
            for (const char *r = value; *r; ++r) {
                if (*r == '\\' && r[1]) *w++ = *++r == 'n' ? '\n' : *r;
                else *w++ = *r;
            }
            *w = '\0';
            for (size_t k = 0; k < sizeof(kTo) / sizeof(kTo[0]); ++k)
                if (strcmp(p, kTo[k].name) == 0) *kTo[k].to = value;
            unsigned at = 0, len = 0;
            if (strcmp(p, "at") == 0 && sscanf(value, "%u %u", &at, &len) == 2) {
                note->at = at;
                note->len = len;
            }
        }
        p = next;
    }
    return text(note->word)[0] != '\0';
}

size_t safir_base64(const uint8_t *in, size_t n, char *out) {
    static const char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = k[v >> 18];
        out[o++] = k[v >> 12 & 63];
        out[o++] = i + 1 < n ? k[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? k[v & 63] : '=';
    }
    return o;
}

const char *safir_anki_version_request(void) { return "{\"action\":\"version\",\"version\":6}"; }

size_t safir_anki_http_head(const char *host, uint16_t port, size_t body_len, char *out, size_t cap) {
    const int w = snprintf(out, cap,
                           "POST / HTTP/1.1\r\nHost: %s:%u\r\nContent-Type: application/json\r\n"
                           "Content-Length: %u\r\nConnection: close\r\n\r\n",
                           host, (unsigned)port, (unsigned)body_len);
    return w < 0 || (size_t)w >= cap ? 0 : (size_t)w;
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

SafirAnkiReply safir_anki_reply(int status, const char *body, size_t len, char *msg, size_t cap) {
    if (status == 0) {
        snprintf(msg, cap, "Anki not reachable (is it open?)");
        return SAFIR_ANKI_NO_ANSWER;
    }
    if (status != 200 || !is_json_object(body, len)) {
        snprintf(msg, cap, "Anki: HTTP %d", status);
        return SAFIR_ANKI_REFUSED;
    }
    /* multi reply: {"result":[{..createDeck..,"error":x},{..addNote..,"error":y}],"error":z}.
     * The top-level error is the last one, the addNote error the one before it. */
    static char errs[8][160];
    static bool nul[8];
    const size_t k = error_values(body, len, errs, nul, 8);
    const char *error = "";
    if (k >= 1 && !nul[k - 1]) error = errs[k - 1];
    else if (k >= 2 && !nul[k - 2]) error = errs[k - 2];
    if (!error[0]) {
        snprintf(msg, cap, "Added to Anki");
        return SAFIR_ANKI_ADDED;
    }
    if (strstr(error, "duplicate")) {
        snprintf(msg, cap, "Already in Anki");
        return SAFIR_ANKI_DUPLICATE;
    }
    snprintf(msg, cap, "Anki: %s", error);
    return SAFIR_ANKI_REFUSED;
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
                    m = safir_utf8_encode((uint32_t)cp, enc);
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
