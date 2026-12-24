#ifndef SAFIR_TEXT_H
#define SAFIR_TEXT_H

#include <stddef.h>
#include "safir_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Writes a recognized line as null-terminated UTF-8. Stops at a whole character when
 * max_buf is reached. Returns the number of bytes written (without the terminator).
 */
size_t safir_text_line_to_utf8(const SafirTextLine *line, char *out_buf, size_t max_buf);

/** One character as UTF-8, without a terminator. Returns 1 to 4, or 0 when it is no character. */
size_t safir_utf8_encode(uint32_t cp, char out[4]);

/** One row of text on the screen. */
typedef struct SafirTextRow {
    const uint32_t *cps;
    size_t n;
} SafirTextRow;

/**
 * The rows that row `at` forms one text with, *first to *last: a row runs on into the next one when
 * it is about as long as the box is wide, does not end a sentence, and the next one opens no quote
 * (a name over a line of dialogue, the choices of a menu and separate sentences stay apart).
 */
void safir_text_same_text(const SafirTextRow *rows, size_t n, size_t at, size_t *first, size_t *last);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_TEXT_H */
