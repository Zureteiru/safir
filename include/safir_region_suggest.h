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

/* The automatic textbox: learns a game's textbox from ordinary full-screen scans.
 *
 * It wants SAFIR_AUTOBOX_SCANS scans with different text whose dialogue starts at about the same
 * height, low on the screen. Pages full of text and centred titles never qualify, so those games keep
 * full-screen scans. The box has a spare line above and below: text that touches its edge, more
 * lines than usual, or no text at all means that the box does not show everything. Then `full` is
 * set, and scans read the whole screen until the text is back in the box. */
#define SAFIR_AUTOBOX_SCANS 3
#define SAFIR_AUTOBOX_TEXT 48

typedef struct {
    SafirRect box;      /* valid when have */
    bool have;
    bool full;          /* scan the whole screen for now */
    bool loose;         /* the edge checks cried wolf: only an empty box counts */
    uint8_t lines;      /* the most lines of Japanese seen in the box */
    uint8_t alarms;     /* edge checks in a row that a full scan did not confirm */
    bool checking;      /* the scan before this one failed an edge check */
    /* the candidate */
    SafirRect text;     /* everything the agreeing scans showed, name lines too */
    int16_t top, low;   /* the highest and the lowest start of a message (a name line may stand above) */
    int16_t med, pitch;
    uint8_t n;
    uint8_t len[SAFIR_AUTOBOX_SCANS];
    uint32_t seen[SAFIR_AUTOBOX_SCANS][SAFIR_AUTOBOX_TEXT];
} SafirAutoBox;

typedef enum {
    SAFIR_AUTOBOX_NONE = 0,
    SAFIR_AUTOBOX_RESCAN, /* the box missed something: read the whole screen now */
    SAFIR_AUTOBOX_SAVE    /* the box is new or has grown: write it down */
} SafirAutoBoxResult;

/* Another game. box: the learned box it already has, or NULL. */
void safir_autobox_reset(SafirAutoBox *a, const SafirRect *box);
/* What the next scan should read. */
SafirRect safir_autobox_rect(const SafirAutoBox *a);
/* After every scan. scanned: the rectangle that was read; res: its text ("" too). */
SafirAutoBoxResult safir_autobox_scan(SafirAutoBox *a, SafirRect scanned, const SafirOcrResult *res);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_REGION_SUGGEST_H */
