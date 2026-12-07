/*
 * include/safir_hook_layout.h: hooked text on the game's own glyphs.
 *
 * A text hook gives the characters, not where the game draws them. One OCR scan of the same
 * line measures the textbox (first glyph, glyph pitch, line height, characters per row); after
 * that every hooked line gets a screen box per character with no screenshot. Pure C (Rule 1).
 */
#ifndef SAFIR_HOOK_LAYOUT_H
#define SAFIR_HOOK_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

#include "safir_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SafirHookGeo {
    int16_t x0, y0;  /* left edge of the first cell, centre of the first row (screen pixels) */
    int16_t pitch16; /* glyph advance in 1/16 pixel (28 glyphs drift less than a pixel) */
    int16_t line_h;  /* row to row */
    int16_t char_h;  /* glyph box height */
    int16_t cols;    /* characters per full row */
} SafirHookGeo;

/* Measures the textbox from an OCR result of the screen that shows the hooked text cps[0..n)
 * ('\n' separates the game's rows). Uses only OCR lines that match the hooked text, so name
 * labels and menus do not count. region: the scan region (for the row width when no row is
 * full). Returns 1 and fills geo when it could measure, else 0. */
int safir_hook_geo_fit(const SafirOcrResult *ocr, const uint32_t *cps, size_t n, SafirRect region,
                       SafirHookGeo *geo);

/* Lays cps[0..n) out on the measured grid: a row per game row, wrapped at geo->cols (closing
 * punctuation hangs on the row before). Empty rows are skipped. Returns the rows written to
 * res (at most SAFIR_MAX_LINES_PER_BOX; the last rows win). */
unsigned safir_hook_geo_layout(const SafirHookGeo *geo, const uint32_t *cps, size_t n, SafirOcrResult *res);

/* games file line: "<16 hex title id> x0 y0 pitch16 line_h char_h cols". */
int safir_hook_geo_format(uint64_t title, const SafirHookGeo *geo, char *out, size_t cap);
/* 1 when line is for title and parsed into geo. */
int safir_hook_geo_parse(const char *line, uint64_t title, SafirHookGeo *geo);

#ifdef __cplusplus
}
#endif

#endif
