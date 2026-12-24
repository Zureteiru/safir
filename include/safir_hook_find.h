#ifndef SAFIR_HOOK_FIND_H
#define SAFIR_HOOK_FIND_H

/*
 * The hook finder: a text hook for a game (or a game version) that no script fits.
 *
 * It takes the line that OCR read from the screen and
 *   1. searches the game's memory for its bytes in the encodings games use; one read error does
 *      not matter, four characters in a row are enough;
 *   2. follows pointers back from each copy, up to three steps, to a place in the game's own
 *      module, which is the same at every start of that game version: a path;
 *   3. reads every path again when the next line is on the screen and keeps the ones that lead to
 *      that line. Two lines later what is left is the hook;
 *   4. checks what is left once more after the game was closed and started again (the seeds below).
 *      A path can lead over a chance neighbour in the heap: it follows every line until the game
 *      closes, and never again (ヴァレット 1.0.1). Only a new start shows that.
 *
 * A path is only read: no break instruction, no stopped game. Pure C11, no libnx: the process is
 * behind callbacks (switch/text_hook.c, and a fake one in tests/test_hook_find.cpp).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { SAFIR_ENC_UTF16, SAFIR_ENC_UTF8, SAFIR_ENC_SJIS, SAFIR_ENC_UTF32, SAFIR_ENC_COUNT } SafirTextEnc;

typedef struct SafirFindRegion {
    uint64_t addr, size;
    bool fixed; /* the module's own data: the same distance from its start every time */
} SafirFindRegion;

typedef struct SafirFindOps {
    void *user;
    int (*read)(void *user, uint64_t addr, void *dst, size_t n); /* 0 on success */
    /* The next writable region at or after *cursor (which it moves on). False: no more. */
    bool (*region)(void *user, uint64_t *cursor, SafirFindRegion *out);
    /* Called about once per 64 KB, with the progress of the whole search. False: stop. */
    bool (*going)(void *user, unsigned percent);
} SafirFindOps;

/* Where a text is: root + off[0], and for each further offset the pointer there plus that offset. */
#define SAFIR_PATH_MAX 4
typedef struct SafirTextPath {
    uint8_t enc, n;
    uint8_t heap; /* the root is the start of the heap, not of the first module: true until the game closes */
    uint8_t proven; /* it led to the text after a new start of the game too */
    uint64_t off[SAFIR_PATH_MAX];
} SafirTextPath;

bool safir_text_path_resolve(const SafirFindOps *ops, const SafirTextPath *p, uint64_t module, uint64_t heap, uint64_t *addr);
/* The string at addr, up to its end mark. Returns the characters written (0: nothing readable). */
size_t safir_text_path_read(const SafirFindOps *ops, uint64_t addr, SafirTextEnc enc, uint32_t *out, size_t cap);

/* A script takes the game's own marks out of its text; here the ones that many games use go, in place:
 * line breaks as \n and #n, <...>, [...], #Word[...], \x, %x, $x, @x, ruby (the word stays), and the
 * speaker as @name@: the rows are the textbox's rows then. Returns the new length. */
size_t safir_text_path_clean(uint32_t *c, size_t n);

/* hooks/local/found.txt: "<title id> <game version> <encoding> m+<hex>[ <hex>...][ ok]" (ok: proven). */
int safir_text_path_format(const char *tid, const char *ver, const SafirTextPath *p, char *out, size_t cap);
bool safir_text_path_parse(const char *line, char tid[17], char ver[24], SafirTextPath *p);

typedef enum {
    SAFIR_FIND_SHORT,     /* too few kana and kanji side by side: a longer line is needed */
    SAFIR_FIND_SAME,      /* still the line before */
    SAFIR_FIND_NO_TEXT,   /* the line is not in the game's memory in a known encoding */
    SAFIR_FIND_NO_PATH,   /* it is, but nothing fixed leads to it */
    SAFIR_FIND_STOPPED,
    SAFIR_FIND_NEXT_LINE, /* so far so good: show the next line */
    SAFIR_FIND_FOUND,     /* found[0..nfound) */
} SafirFindState;

#define SAFIR_FIND_LINE 64   /* characters of the line that are used */
#define SAFIR_FIND_HITS 128
#define SAFIR_FIND_NODES 1024
#define SAFIR_FIND_PATHS 320
#define SAFIR_FIND_CHUNK 0x10000
#define SAFIR_FIND_CHECKS 2  /* lines a path has to follow */
#define SAFIR_FIND_MAX_FOUND 3
#define SAFIR_FIND_SEEDS 16     /* paths of an earlier search, for one game version */
#define SAFIR_FIND_SEED_LINES 2 /* lines in a row such a path has to follow */
#define SAFIR_FIND_SEED_TRIES 4 /* lines without success: none of them fits */

typedef struct SafirFind {
    SafirFindOps ops;
    uint64_t module, heap;
    /* the line and its bytes in each encoding */
    uint32_t line[SAFIR_FIND_LINE];
    unsigned line_n;
    uint8_t bytes[SAFIR_ENC_COUNT][SAFIR_FIND_LINE * 4];
    uint16_t at[SAFIR_ENC_COUNT][SAFIR_FIND_LINE + 1]; /* where each character begins; equal to the next: not possible */
    uint32_t filter[2048];
    struct { uint32_t v; uint8_t enc, pos, skip, used; } slot[1024];
    struct { uint64_t addr; uint8_t run, enc, pos; } hit[SAFIR_FIND_HITS]; /* addr: where the line would begin; from pos on it is there */
    unsigned nhit;
    struct { uint64_t addr; uint16_t up, off; uint8_t level, enc; } node[SAFIR_FIND_NODES];
    unsigned nnode;
    uint16_t order[SAFIR_FIND_NODES];
    struct { SafirTextPath p; uint64_t cover; uint32_t rank; } path[SAFIR_FIND_PATHS];
    unsigned npath, checks, rounds;
    SafirTextPath seed[SAFIR_FIND_SEEDS];
    uint8_t followed[SAFIR_FIND_SEEDS];
    unsigned nseed, tries;
    SafirTextPath found[SAFIR_FIND_MAX_FOUND];
    unsigned nfound;
    /* for the log */
    uint64_t searched; /* bytes of one pass */
    unsigned copies;   /* copies of the line that were a string of their own */
    uint64_t total, done;
    uint8_t chunk[SAFIR_FIND_CHUNK + 256];
} SafirFind; /* about 125 KB */

/* Two readings of one text (an OCR error or two apart), or a part of it. */
bool safir_find_same(const uint32_t *a, size_t na, const uint32_t *b, size_t nb);

void safir_find_begin(SafirFind *f, const SafirFindOps *ops, uint64_t module, uint64_t heap);
/* After FOUND: the paths that are worth a check at the next start, the found ones first. 0: a found one
 * is in the heap, so there is nothing to keep. */
unsigned safir_find_keep(const SafirFind *f, SafirTextPath *out, unsigned cap);
/* After begin: a path of an earlier search. It is only read and compared with the screen: with seeds
 * safir_find_line() never searches (which costs the game seconds). FOUND: found[] is proven. NO_PATH:
 * none fits; without the seeds (safir_find_unseed) the same line starts a search.
 * False: not a path the finder can have made, or no room. */
bool safir_find_seed(SafirFind *f, const SafirTextPath *p);
void safir_find_unseed(SafirFind *f);
/* The line that is on the screen now. Searches, or checks the paths of the line before. */
SafirFindState safir_find_line(SafirFind *f, const uint32_t *cps, size_t n);

#ifdef __cplusplus
}
#endif
#endif
