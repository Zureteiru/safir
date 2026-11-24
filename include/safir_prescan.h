/*
 * include/safir_prescan.h
 *
 * Instant scans: while the overlay is hidden, a background thread takes a screenshot every
 * few hundred ms and reduces the textbox to a 1/8-scale grey thumbnail (picojpeg's reduce
 * mode: one DC value per 8x8 block, no IDCT, a few ms). When the thumbnail has changed since
 * the last OCR and then holds still for one poll (the text finished typing out), the thread
 * runs the normal scan, so opening the overlay shows the result at once.
 *
 * Pure C, no libnx: the decision logic is host-tested.
 */
#ifndef SAFIR_PRESCAN_H
#define SAFIR_PRESCAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "safir_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Largest thumbnail: the full 1280x720 screen at 1/8 scale. */
#define SAFIR_THUMB_MAX (160 * 90)

/* 1/8-scale grey thumbnail of rect: ceil(w/8) x ceil(h/8) bytes (rect is snapped outward to
 * the 8-pixel block grid). Uses picojpeg (not thread safe). Returns 0 or SAFIR_JPEG_E_*. */
int safir_jpeg_thumb8(const uint8_t *jpeg, size_t jpeg_size, SafirRect rect, uint8_t *out, size_t out_cap,
                      uint16_t *out_w, uint16_t *out_h);

/* Number of cells whose grey level differs by more than thr. */
uint32_t safir_thumb_diff(const uint8_t *a, const uint8_t *b, size_t n, uint8_t thr);

typedef enum {
    SAFIR_PRESCAN_NONE = 0, /* nothing to do this poll */
    SAFIR_PRESCAN_RUN_OCR,  /* new text that has stopped changing: scan now */
} SafirPrescanAction;

typedef struct SafirPrescan {
    uint8_t last[SAFIR_THUMB_MAX];  /* previous poll */
    uint8_t ocr[SAFIR_THUMB_MAX];   /* the poll the cached scan was taken from */
    uint16_t w, h;                  /* thumbnail size of last[] (a region change resets) */
    bool have_last, have_ocr;
    uint32_t last_diff_to_ocr;      /* cells changed between the last poll and ocr[] */
    uint32_t last_diff_to_prev;     /* cells changed between the last two polls */
    uint64_t last_poll_ms, last_ocr_ms, last_change_ms;
    uint8_t stable_polls;           /* polls in a row that matched the one before */
} SafirPrescan;

void safir_prescan_reset(SafirPrescan *p);

/* Cells that must change for "new text": 1/400 of the thumbnail, at least 12. */
uint32_t safir_prescan_change_cells(size_t n);

/* Feeds one poll's thumbnail. Returns RUN_OCR when the picture differs from the cached scan's,
 * has stopped changing, and the last OCR is at least min_gap_ms old. */
SafirPrescanAction safir_prescan_step(SafirPrescan *p, const uint8_t *thumb, uint16_t w, uint16_t h, uint64_t now_ms,
                                      uint32_t min_gap_ms);

/* The scan triggered by the last step() succeeded: its picture is now the cached one. */
void safir_prescan_mark_ocr(SafirPrescan *p, uint64_t now_ms);

/* On open: does the cached scan still match the screen? True when the last poll is at most
 * max_age_ms old and matched the cached scan's picture. */
bool safir_prescan_cache_valid(const SafirPrescan *p, uint64_t now_ms, uint32_t max_age_ms);

/* Poll interval: fast while the screen changes, slower after a quiet minute. */
uint32_t safir_prescan_interval_ms(const SafirPrescan *p, uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* SAFIR_PRESCAN_H */
