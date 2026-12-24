/*
 * include/safir_anki.h
 *
 * Anki mining through AnkiConnect (the Anki add-on that takes JSON over HTTP, port 8765), on fixed
 * buffers. One button adds the word in the popup to a deck, which is made if it is missing. A word
 * that the deck has already is not added twice. Two kinds of card:
 *
 * - Basic: the first field is the word, the second has the reading, numbered senses, the line it
 *   came from with the word in bold, and the game (the cards of vnreader's runtime/src/anki.cpp).
 * - Lapis (github.com/donkuri/lapis) and note types with the same field names: every part has its
 *   own field, and the game's picture goes in "Picture".
 *
 * Pure C: the socket side is switch/anki_net.c.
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

/* The fields of a Lapis note type hold the parts of a card one by one. */
#define SAFIR_LAPIS_WORD "Expression"
#define SAFIR_LAPIS_ANSWER "MainDefinition"
bool safir_anki_fields_are_lapis(const char (*fields)[64], int n);
/* The settings name such a note type (front and back are the two fields above). */
bool safir_anki_is_lapis(const SafirAnkiSettings *s);

/* A card before it has a form. UTF-8; NULL or "" for what is missing. */
typedef struct {
    const char *word, *reading, *gloss;
    const char *pitch;    /* downstep positions, "0,2" */
    const char *sentence; /* the line, with the word's place in it in bytes */
    uint32_t at, len;
    const char *source;   /* the game */
    const char *picture;  /* the file's name in Anki's media folder */
} SafirAnkiNote;

/* The request body: createDeck then addNote, in one "multi" call. 0 when it does not fit.
 * *split is 0, or the place in the body where the picture's bytes go in, as base64. */
size_t safir_anki_add_note_request(const SafirAnkiSettings *s, const SafirAnkiNote *note, char *out, size_t cap,
                                   size_t *split);

/* A note as a text file and back: the cards that wait for the PC. Read changes `text` and points
 * into it; false when it is not such a file. Write returns 0 when it does not fit. */
size_t safir_anki_note_write(const SafirAnkiNote *note, char *out, size_t cap);
bool safir_anki_note_read(char *text, SafirAnkiNote *note);

/* Base64 of n bytes, no line breaks: 4 characters for every 3 bytes begun. Returns their count. */
size_t safir_base64(const uint8_t *in, size_t n, char *out);

/* {"action":"version","version":6}: the probe for the PC finder. */
const char *safir_anki_version_request(void);

/* The head of an HTTP/1.1 POST of `body_len` bytes to host:port. 0 when it does not fit. */
size_t safir_anki_http_head(const char *host, uint16_t port, size_t body_len, char *out, size_t cap);

/* Status code of an HTTP reply (0: not HTTP) and where its body starts. */
int safir_anki_http_status(const char *resp, size_t len, const char **body, size_t *body_len);

/* An addNote reply, and what to tell the reader about it ("Added to Anki", "Already in Anki", ...).
 * status 0 = no connection. */
typedef enum { SAFIR_ANKI_NO_ANSWER, SAFIR_ANKI_REFUSED, SAFIR_ANKI_DUPLICATE, SAFIR_ANKI_ADDED } SafirAnkiReply;
SafirAnkiReply safir_anki_reply(int status, const char *body, size_t len, char *msg, size_t cap);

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
