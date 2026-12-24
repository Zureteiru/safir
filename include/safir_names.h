#ifndef SAFIR_NAMES_H
#define SAFIR_NAMES_H

/*
 * Names of people and places (names.bin, tools/build_names.py): JMnedict, and the characters of
 * the running game. Everything stays on the SD card; a lookup reads two or three rows of buckets.
 * Without the file nothing is found and nothing else changes. Pure C11.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAFIR_NAMES_GAME 384    /* names of one game (GAME_MAX in the build script) */
#define SAFIR_NAMES_BUCKET 4096 /* largest bucket (BUCKET_MAX) */
#define SAFIR_NAMES_KEY 24      /* characters of a name (KEY_MAX) */

typedef struct SafirNames {
    FILE *f;
    uint32_t games, games_at; /* the table of games in the file */
    uint64_t title;
    uint16_t n;                         /* names of `title` */
    uint32_t hash[SAFIR_NAMES_GAME];    /* sorted */
} SafirNames;

typedef struct SafirName {
    uint8_t chars; /* of the text */
    bool game;     /* a character of the running game */
    char reading[80];
    char gloss[408]; /* '\n' between glosses */
} SafirName;

/* A word of a line, as safir_dict_segment_line gives them (in order, gaps allowed). */
typedef struct SafirSpan {
    uint16_t start, len;
    bool name;
} SafirSpan;

bool safir_names_open(SafirNames *nm, const char *path);
void safir_names_close(SafirNames *nm);
/* Reads the names of this game's characters (nothing to do when it is the same title). */
void safir_names_title(SafirNames *nm, uint64_t title);

/* The names cps starts with: the game's own first, then longer before shorter. A text that starts in
 * hiragana gets only the game's. */
size_t safir_names_find(SafirNames *nm, const uint32_t *cps, size_t n, SafirName *out, size_t max);

/* Puts the names of a line into its word split: the game's characters, a name in front of さん and
 * the like, and characters that the dictionary could only take one by one. A name never starts or
 * ends inside a word. Returns the new number of spans (at most max). */
size_t safir_names_split(SafirNames *nm, const uint32_t *cps, size_t n, SafirSpan *spans, size_t count, size_t max);

#ifdef __cplusplus
}
#endif
#endif
