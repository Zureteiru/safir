/*
 * include/safir_fit.h
 *
 * Fits the characters of one text line to the picture: which columns belong to which glyph.
 * The characters are known (from the OCR or from a text hook) and so is roughly where each
 * one is; the ink says exactly where. Every boundary is placed by itself, so an error at one
 * character never adds up along the line, and a bracket or a full stop, whose ink fills only
 * half of its cell, does not stretch the rest.
 */
#ifndef SAFIR_FIT_H
#define SAFIR_FIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAFIR_FIT_MAX_W 1280

typedef struct SafirFitSpan {
    int16_t x0, x1; /* the character's cell, columns; cells never overlap */
    int16_t g0, g1; /* its glyph with a small margin, never a neighbour's ink */
} SafirFitSpan;

/* How the game draws its text, measured by safir_fit_ends(): all zero = not known yet. */
typedef struct SafirFitFont {
    int8_t dark, fixed; /* dark on light; a fixed cell for every character */
    int16_t range;      /* grey levels between background and text */
    int32_t pitch16;    /* a full-width character's advance, 1/16 columns */
} SafirFitFont;

/* gray: w x h pixels of the line (rows `stride` apart). dark: 1 dark text on light, 0 light on
 * dark, -1 not known (both are tried). centre[i]: about where character i's middle is, in 1/16 columns, off by the same
 * amount for the whole line at most (up to half a character). pitch16: a full-width
 * character's advance in 1/16 columns, 0 = take it from the centres. With a pitch (a hooked row
 * on a grid measured before) only the first centre counts, to a third of a character, and every
 * other character follows the one before it. font: what safir_fit_ends() measured, or NULL.
 * False: no usable ink, nothing written. */
bool safir_fit_line(const uint8_t *gray, size_t stride, unsigned w, unsigned h, int dark, const uint32_t *cps,
                    const int32_t *centre, unsigned n, int32_t pitch16, const SafirFitFont *font, SafirFitSpan *out);

/* For a hooked row: how many of the characters cps[0..n_max) does it hold? cost[k] says how badly the
 * first n_min + k of them explain the ink: up to 5 per character for the right count, some
 * hundred more for a character that is not there or a glyph that is left over; -1 when they do not
 * fit in. centre0: the middle of the first character, 1/16 columns, good to a third of a character;
 * every other one follows the one before it. font: the first call measures it, the next ones
 * use it, so that a row with one bracket can be judged too. False: no usable ink. */
bool safir_fit_ends(const uint8_t *gray, size_t stride, unsigned w, unsigned h, SafirFitFont *font, const uint32_t *cps,
                    int32_t centre0, unsigned n_min, unsigned n_max, int32_t pitch16, int32_t *cost);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_FIT_H */
