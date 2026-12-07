/*
 * core/fix/safir_fix.c: fix files and HTTP responses (include/safir_fix.h).
 */
#include "safir_fix.h"

#include <stdio.h>
#include <string.h>

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int safir_fix_verify(const char *file, size_t len, const uint8_t pk[32], const char **body, size_t *body_len) {
    static const char head[] = "safir-sig ";
    const size_t hl = sizeof(head) - 1;
    if (!file || len < hl + 128 + 1 || memcmp(file, head, hl) != 0) return 0;
    uint8_t sig[64];
    for (int i = 0; i < 64; ++i) {
        const int a = hexval(file[hl + 2 * i]), b = hexval(file[hl + 2 * i + 1]);
        if (a < 0 || b < 0) return 0;
        sig[i] = (uint8_t)(a * 16 + b);
    }
    size_t p = hl + 128;
    if (p < len && file[p] == '\r') p++;
    if (p >= len || file[p] != '\n') return 0;
    p++;
    if (!safir_ed25519_verify(sig, (const uint8_t *)file + p, len - p, pk)) return 0;
    if (body) *body = file + p;
    if (body_len) *body_len = len - p;
    return 1;
}

/* One line (without the line end) from it->p; advances past it. 0 at the end. */
static int next_line(SafirFixIter *it, const char **s, size_t *n) {
    if (it->p >= it->end) return 0;
    const char *e = it->p;
    while (e < it->end && *e != '\n') ++e;
    *s = it->p;
    *n = (size_t)(e - it->p);
    if (*n && (*s)[*n - 1] == '\r') (*n)--;
    it->p = e < it->end ? e + 1 : e;
    it->line_no++;
    return 1;
}

static int plain_name(const char *s) {
    if (!s[0] || s[0] == '.') return 0;
    for (const char *c = s; *c; ++c)
        if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '.' ||
              *c == '_' || *c == '-'))
            return 0;
    return 1;
}

int safir_fix_begin(SafirFixIter *it, const char *body, size_t len) {
    it->p = body;
    it->end = body + len;
    it->line_no = 0;
    const char *s;
    size_t n;
    if (!next_line(it, &s, &n)) return 0;
    return n == 11 && memcmp(s, "safir-fix 1", 11) == 0;
}

int safir_fix_next(SafirFixIter *it, SafirFixEntry *e) {
    const char *s;
    size_t n;
    memset(e, 0, sizeof(*e));
    for (;;) {
        if (!next_line(it, &s, &n)) return 0;
        if (n == 0 || s[0] == '#') continue;
        if (n >= sizeof(e->line)) return -1;
        char l[sizeof(e->line)];
        memcpy(l, s, n);
        l[n] = 0;
        char kw[16], a[96];
        unsigned long long cnt = 0;
        if (sscanf(l, "%15s", kw) != 1) return -1;
        if (!strcmp(kw, "title")) {
            if (sscanf(l, "title %16s", e->title) != 1 || strlen(e->title) != 16) return -1;
            for (int i = 0; i < 16; ++i)
                if (hexval(e->title[i]) < 0) return -1;
            e->kind = SAFIR_FIX_TITLE;
            return 1;
        }
        if (!strcmp(kw, "index")) {
            if (sscanf(l, "index %95s", a) != 1 || !plain_name(a)) return -1;
            memcpy(e->name, a, strlen(a) + 1);
            e->kind = SAFIR_FIX_INDEX;
            return 1;
        }
        if (!strcmp(kw, "reloc")) {
            memcpy(e->line, l + 6, n - 6 + 1);
            e->kind = SAFIR_FIX_RELOC;
            return 1;
        }
        if (!strcmp(kw, "script")) {
            if (sscanf(l, "script %95s %llu", a, &cnt) != 2 || !plain_name(a)) return -1;
            if (cnt > (unsigned long long)(it->end - it->p)) return -1;
            memcpy(e->name, a, strlen(a) + 1);
            e->data = it->p;
            e->len = (size_t)cnt;
            it->p += cnt;
            if (it->p < it->end && *it->p == '\n') it->p++;
            e->kind = SAFIR_FIX_SCRIPT;
            return 1;
        }
        /* an unknown keyword: from a newer server, skipped */
    }
}

int safir_http_response(const char *buf, size_t len, int *status, const char **body, size_t *body_len) {
    if (!buf || len < 12 || memcmp(buf, "HTTP/1.", 7) != 0) return 0;
    int st = 0;
    for (size_t i = 9; i < 12; ++i) {
        if (buf[i] < '0' || buf[i] > '9') return 0;
        st = st * 10 + (buf[i] - '0');
    }
    for (size_t i = 0; i + 3 < len; ++i)
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            if (status) *status = st;
            if (body) *body = buf + i + 4;
            if (body_len) *body_len = len - (i + 4);
            return 1;
        }
    return 0;
}
