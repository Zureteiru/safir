/*
 * include/safir_region_suggest.h
 *
 * Guesses a game's textbox from one full-screen scan (the idea of Rubi for Vita's
 * vjo_region_suggest): lines of plausible text height are grouped when they sit under each
 * other, have similar heights and line up; the group with the most kana/kanji is the
 * dialogue, padded by half a line and grown to hold three lines. Pure C, host-tested.
 */
#ifndef SAFIR_REGION_SUGGEST_H
#define SAFIR_REGION_SUGGEST_H

#include <stdbool.h>
#include "safir_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* True and *out set when a textbox was found (screen pixels, 1280x720, even x/y/w/h). */
bool safir_region_suggest(const SafirOcrResult *res, SafirRect *out);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_REGION_SUGGEST_H */
