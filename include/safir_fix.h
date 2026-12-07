/*
 * include/safir_fix.h: signed hook fixes from the fix server (pure C, Rule 1).
 *
 * A fix file is "safir-sig <128 hex: Ed25519 signature of the body>\n" followed by the body:
 *   safir-fix 1
 *   title <16 hex title id>
 *   index <script name>                      the title's script when index.txt has none
 *   reloc <game ver> <script ver> <old emu hex> <new emu hex>   (a hooks/relocs.txt line)
 *   script <name> <byte count>\n<bytes>      a hook script (read before hooks/)
 * Lines in any order after "title"; unknown keywords are skipped (newer servers).
 */
#ifndef SAFIR_FIX_H
#define SAFIR_FIX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SHA-512 (FIPS 180-4), streaming. */
typedef struct SafirSha512 {
    uint64_t h[8];
    uint8_t buf[128];
    uint64_t total;
    size_t used;
} SafirSha512;
void safir_sha512_init(SafirSha512 *s);
void safir_sha512_update(SafirSha512 *s, const void *data, size_t len);
void safir_sha512_final(SafirSha512 *s, uint8_t out[64]);

/* Ed25519 signature check (RFC 8032; TweetNaCl's arithmetic). 1: valid. */
int safir_ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t len, const uint8_t pk[32]);

/* Checks the signature line; on success *body is the signed body. 1: valid, 0: not. */
int safir_fix_verify(const char *file, size_t len, const uint8_t pk[32], const char **body, size_t *body_len);

typedef enum SafirFixKind {
    SAFIR_FIX_END = 0,
    SAFIR_FIX_TITLE,
    SAFIR_FIX_INDEX,
    SAFIR_FIX_RELOC,
    SAFIR_FIX_SCRIPT
} SafirFixKind;

typedef struct SafirFixEntry {
    SafirFixKind kind;
    char title[17];    /* TITLE */
    char name[96];     /* INDEX, SCRIPT: a plain file name (letters, digits, . _ -) */
    char line[160];    /* RELOC: the relocs.txt line */
    const char *data;  /* SCRIPT: the bytes, inside the body */
    size_t len;
} SafirFixEntry;

typedef struct SafirFixIter {
    const char *p, *end;
    int line_no;
} SafirFixIter;

/* body must start with "safir-fix 1". 1: ok. */
int safir_fix_begin(SafirFixIter *it, const char *body, size_t len);
/* 1: an entry, 0: the end, -1: a malformed body (stop, use nothing). */
int safir_fix_next(SafirFixIter *it, SafirFixEntry *e);

/* An HTTP/1.x response in buf: status code and body (after the blank line). 1: parsed. */
int safir_http_response(const char *buf, size_t len, int *status, const char **body, size_t *body_len);

#ifdef __cplusplus
}
#endif

#endif
