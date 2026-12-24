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
    int16_t wrap_w;  /* 0 = fixed-pitch monospace (wrap at cols); >0 = proportional row width (screen px) */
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

/* A game can draw text in more than one place (a textbox and full-screen pages): up to this
 * many measured layouts are kept per game, and each open checks which one the screen shows. */
#define SAFIR_HOOK_GEO_MAX 4
/* safir_hook_geo_score() at or above this: the screen shows the text on that layout. */
#define SAFIR_HOOK_SCORE_PASS 600

/* The decode scale for safir_hook_geo_score: 1 (every pixel) for small glyphs, else 2. */
int safir_hook_geo_scale(const SafirHookGeo *geo);

/* 1 when a and b are the same textbox (a new measurement of it, not another place). */
int safir_hook_geo_same(const SafirHookGeo *a, const SafirHookGeo *b);

/* The screen rectangle safir_hook_geo_score() reads for cps on geo (even x, y, w, h; clamped
 * to the screen). Zero size when nothing can be laid out. work: scratch, overwritten. */
SafirRect safir_hook_geo_band(const SafirHookGeo *geo, const uint32_t *cps, size_t n, SafirOcrResult *work);

/* How well the screen shows cps laid out on geo, -1000..1000: the correlation between the
 * ink in each glyph cell (plus up to two empty cells after each row) and the ink the
 * character should have (none for a space or past the end, little for punctuation, more for
 * kana, most for kanji). gray: the band (safir_hook_geo_band) decoded at
 * safir_hook_geo_scale(geo), ((w+s-1)/s) x ((h+s-1)/s) bytes, as safir_jpeg_crop_multi()
 * writes it. Below -800: a kana or kanji cell is blank (-9xx) or the second cell after a
 * row shows as much ink as the text (-800), whatever the correlation. *cells: the
 * cells used. work: scratch for the layout (overwritten). Fewer than 6 cells, or no
 * contrast in either list, gives -1000. */
int safir_hook_geo_score(const SafirHookGeo *geo, const uint32_t *cps, size_t n, const uint8_t *gray, SafirRect band,
                         SafirOcrResult *work, int *cells);

/* Moves the laid-out characters (res from safir_hook_geo_layout) onto their glyphs in the
 * decoded grayscale band (at scale sc), row by row (include/safir_fit.h). Returns the number of
 * rows found; the others keep the grid. *max_dx_out: how far a letter moved at most, pixels. */
int safir_hook_geo_refine_ex(const SafirHookGeo *geo, const uint8_t *gray, SafirRect band, int sc, SafirOcrResult *res,
                             int *max_dx_out);
int safir_hook_geo_refine(const SafirHookGeo *geo, const uint8_t *gray, SafirRect band, int sc, SafirOcrResult *res);

/* The layout and the refinement in one, and between them the picture corrects how many characters a
 * wrapped row holds. gray: the band from safir_hook_geo_band() at scale sc, or NULL (grid only).
 * Returns the rows in res. */
unsigned safir_hook_geo_place(const SafirHookGeo *geo, const uint32_t *cps, size_t n, const uint8_t *gray, SafirRect band,
                              int sc, SafirOcrResult *res, int *max_dx_out);

/* games file line: "<16 hex title id> x0 y0 pitch16 line_h char_h cols wrap_w". */
int safir_hook_geo_format(uint64_t title, const SafirHookGeo *geo, char *out, size_t cap);
/* 1 when line is for title and parsed into geo; *is_legacy is 1 for older 6-field lines without wrap_w. */
int safir_hook_geo_parse_ex(const char *line, uint64_t title, SafirHookGeo *geo, int *is_legacy);
/* 1 when line is for title and parsed into geo. */
int safir_hook_geo_parse(const char *line, uint64_t title, SafirHookGeo *geo);
/* 1 when a mono fit (wrap_w == 0) is too short or bracket-ambiguous to trust/persist. */
int safir_hook_geo_is_provisional(const SafirHookGeo *geo, const uint32_t *cps, size_t n);

#ifdef __cplusplus
}
#endif

#endif
