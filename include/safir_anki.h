/*
 * include/safir_anki.h
 *
 * Anki mining through AnkiConnect (the Anki add-on that takes JSON over HTTP, port 8765), the
 * same cards and requests as vnreader's runtime/src/anki.cpp, on fixed buffers. One button adds
 * the word in the popup as a Basic note: Front = the word, Back = reading, numbered senses, the
 * line it came from with the word in bold, and the game. The deck is made if missing; a word
 * already in the deck is not added twice. Pure C: the socket side is switch/anki_net.c.
 */
#ifndef SAFIR_ANKI_H
#define SAFIR_ANKI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAFIR_ANKI_PORT 8765

typedef struct {
    char host[48];  /* "192.168.1.20"; empty: not set up */
    char deck[64];
    char model[32];
    char front[32], back[32]; /* field names (they differ in a localised Anki) */
    char key[64];             /* AnkiConnect's apiKey, when it has one */
} SafirAnkiSettings;

void safir_anki_settings_default(SafirAnkiSettings *s);

/* The card's two fields (HTML). `line` is the whole recognized line, `start`/`matched` the
 * word's place in it. False when a field does not fit (it is then cut, still valid). */
bool safir_anki_card(const char *headword, const char *reading, const char *gloss, const uint32_t *line,
                     size_t line_len, size_t start, size_t matched, const char *source, char *front,
                     size_t front_cap, char *back, size_t back_cap);

/* The request body: createDeck then addNote, in one "multi" call. 0 when it does not fit. */
size_t safir_anki_add_note_request(const SafirAnkiSettings *s, const char *front, const char *back, char *out,
                                   size_t cap);

/* {"action":"version","version":6}: the probe for the PC finder. */
const char *safir_anki_version_request(void);

/* A full HTTP/1.1 POST of `body` to host:port. 0 when it does not fit. */
size_t safir_anki_http_post(const char *host, uint16_t port, const char *body, char *out, size_t cap);

/* Status code of an HTTP reply (0: not HTTP) and where its body starts. */
int safir_anki_http_status(const char *resp, size_t len, const char **body, size_t *body_len);

/* What to tell the reader about an addNote reply ("Added to Anki", "Already in Anki", ...).
 * status 0 = no connection. */
const char *safir_anki_reply_message(int status, const char *body, size_t len, char *msg, size_t cap);

/* AnkiConnect's version from a version reply; -2 when it answered with an error (needs a key),
 * -1 when it is not AnkiConnect. */
int safir_anki_version_of(int status, const char *body, size_t len);

/* {"action":<action>,"version":6[,"key"][,"params":{"modelName":<model>}]}: deckNames,
 * modelNames (model NULL) or modelFieldNames (model set). 0 when it does not fit. */
size_t safir_anki_list_request(const SafirAnkiSettings *s, const char *action, const char *model, char *out,
                               size_t cap);

/* The strings of a reply's "result" array (JSON escapes decoded to UTF-8), up to max; names
 * of 64 bytes or more are left out. -1 when the reply is not a list (error, not HTTP 200). */
int safir_anki_parse_names(int status, const char *body, size_t len, char (*names)[64], int max);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_ANKI_H */
