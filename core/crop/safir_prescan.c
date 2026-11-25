/*
 * core/crop/safir_prescan.c
 *
 * Change detection for instant scans (see include/safir_prescan.h).
 */
#include "safir_prescan.h"
#include "safir_crop.h"
#include "picojpeg.h"
#include <string.h>

typedef struct {
    const uint8_t *data;
    size_t size, pos;
} ThumbSource;

static unsigned char thumb_need_bytes(unsigned char *buf, unsigned char buf_size, unsigned char *actually_read,
                                      void *user) {
    ThumbSource *src = (ThumbSource *)user;
    size_t n = src->size - src->pos;
    if (n > buf_size) n = buf_size;
    memcpy(buf, src->data + src->pos, n);
    src->pos += n;
    *actually_read = (unsigned char)n;
    return 0;
}

int safir_jpeg_thumb8(const uint8_t *jpeg, size_t jpeg_size, SafirRect rect, uint8_t *out, size_t out_cap,
                      uint16_t *out_w, uint16_t *out_h) {
    if (!jpeg || jpeg_size < 4 || !out || rect.w == 0 || rect.h == 0) return SAFIR_JPEG_E_ARG;
    const uint32_t bx0 = rect.x / 8u, by0 = rect.y / 8u;
    const uint32_t bx1 = ((uint32_t)rect.x + rect.w + 7u) / 8u, by1 = ((uint32_t)rect.y + rect.h + 7u) / 8u;
    const uint32_t tw = bx1 - bx0, th = by1 - by0;
    if ((size_t)tw * th > out_cap) return SAFIR_JPEG_E_ARG;

    ThumbSource src = { jpeg, jpeg_size, 0 };
    pjpeg_image_info_t info;
    memset(&info, 0, sizeof(info));
    unsigned char rc = pjpeg_decode_init(&info, thumb_need_bytes, &src, 1 /* reduce: DC only */);
    if (rc != 0) return SAFIR_JPEG_E_DECODE_BASE - (int)rc;
    if (bx1 * 8u > ((uint32_t)info.m_width + 7u) / 8u * 8u || by1 * 8u > ((uint32_t)info.m_height + 7u) / 8u * 8u)
        return SAFIR_JPEG_E_GEOMETRY;

    /* Blocks per MCU: 1x1 (grey, H1V1), 1x2 (H1V2: Switch screenshots), 2x1, 2x2. In reduce
     * mode block (c, r) of an MCU is one pixel at offset r * 128 + c * 64. */
    const uint32_t mcu_bw = (uint32_t)info.m_MCUWidth / 8u, mcu_bh = (uint32_t)info.m_MCUHeight / 8u;
    memset(out, 0, (size_t)tw * th);
    for (int my = 0; my < info.m_MCUSPerCol; ++my) {
        const uint32_t row0 = (uint32_t)my * mcu_bh; /* first block row of this MCU row */
        if (row0 >= by1) break;                      /* below the rectangle: stop decoding */
        for (int mx = 0; mx < info.m_MCUSPerRow; ++mx) {
            const uint32_t col0 = (uint32_t)mx * mcu_bw;
            const bool wanted = row0 + mcu_bh > by0 && col0 < bx1 && col0 + mcu_bw > bx0;
            pjpeg_set_skip_pixels(wanted ? 0 : 1); /* outside: read the data, make no pixels */
            rc = pjpeg_decode_mcu();
            if (rc == PJPG_NO_MORE_BLOCKS) goto done;
            if (rc != 0) return SAFIR_JPEG_E_DECODE_BASE - (int)rc;
            if (!wanted) continue;
            for (uint32_t r = 0; r < mcu_bh; ++r) {
                const uint32_t by = row0 + r;
                if (by < by0 || by >= by1) continue;
                for (uint32_t c = 0; c < mcu_bw; ++c) {
                    const uint32_t bx = col0 + c;
                    if (bx < bx0 || bx >= bx1) continue;
                    const int off = (int)(r * 128u + c * 64u);
                    uint32_t g;
                    if (info.m_scanType == PJPG_GRAYSCALE) g = info.m_pMCUBufR[off];
                    else g = (77u * info.m_pMCUBufR[off] + 150u * info.m_pMCUBufG[off] + 29u * info.m_pMCUBufB[off]) >> 8;
                    out[(size_t)(by - by0) * tw + (bx - bx0)] = (uint8_t)g;
                }
            }
        }
    }
done:
    if (out_w) *out_w = (uint16_t)tw;
    if (out_h) *out_h = (uint16_t)th;
    return 0;
}

uint32_t safir_thumb_diff(const uint8_t *a, const uint8_t *b, size_t n, uint8_t thr) {
    uint32_t changed = 0;
    for (size_t i = 0; i < n; ++i) {
        int d = (int)a[i] - (int)b[i];
        if (d > thr || -d > thr) ++changed;
    }
    return changed;
}

/* Grey levels a block mean must move by to count: JPEG noise between two captures of the
 * same frame is 0-2, a line of text over a box moves its blocks by 10-60. */
#define PRESCAN_CELL_THR 8u

void safir_prescan_reset(SafirPrescan *p) {
    if (p) memset(p, 0, sizeof(*p));
}

/* Cells changed between a and b (w wide), inside the text area when there is one. */
static uint32_t area_diff(const SafirPrescan *p, const uint8_t *a, const uint8_t *b, uint16_t w, uint16_t h) {
    if (!p->have_mask) return safir_thumb_diff(a, b, (size_t)w * h, PRESCAN_CELL_THR);
    uint32_t changed = 0;
    for (uint16_t y = p->my0; y < p->my1 && y < h; ++y)
        changed += safir_thumb_diff(a + (size_t)y * w + p->mx0, b + (size_t)y * w + p->mx0,
                                    (size_t)((p->mx1 < w ? p->mx1 : w) - p->mx0), PRESCAN_CELL_THR);
    return changed;
}

static size_t area_cells(const SafirPrescan *p, uint16_t w, uint16_t h) {
    if (!p->have_mask) return (size_t)w * h;
    const uint16_t x1 = p->mx1 < w ? p->mx1 : w, y1 = p->my1 < h ? p->my1 : h;
    return (size_t)(x1 - p->mx0) * (size_t)(y1 - p->my0);
}

void safir_prescan_set_text_area(SafirPrescan *p, uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
    if (!p) return;
    p->have_mask = x1 > x0 && y1 > y0 && x0 < p->w && y0 < p->h;
    p->mx0 = x0;
    p->my0 = y0;
    p->mx1 = x1;
    p->my1 = y1;
}

uint32_t safir_prescan_change_cells(size_t n) {
    uint32_t c = (uint32_t)(n / 400u);
    return c < 12u ? 12u : c;
}

SafirPrescanAction safir_prescan_step(SafirPrescan *p, const uint8_t *thumb, uint16_t w, uint16_t h, uint64_t now_ms,
                                      uint32_t min_gap_ms) {
    if (!p || !thumb || w == 0 || h == 0 || (size_t)w * h > SAFIR_THUMB_MAX) return SAFIR_PRESCAN_NONE;
    const size_t n = (size_t)w * h;
    if (p->have_last && (p->w != w || p->h != h)) { /* textbox changed: start over */
        p->have_last = p->have_ocr = p->have_mask = false;
        p->stable_polls = 0;
        p->differs_since_ms = 0;
    }
    const uint32_t need = safir_prescan_change_cells(area_cells(p, w, h));
    /* "Still": at most a blinking cursor's worth of cells moved since the last poll. */
    const uint32_t noise = need / 3u;
    p->last_diff_to_prev = p->have_last ? area_diff(p, thumb, p->last, w, h) : 0xFFFFFFFFu;
    if (p->have_last && p->last_diff_to_prev <= noise) {
        if (p->stable_polls < 255) p->stable_polls++;
    } else {
        p->stable_polls = 0;
        p->last_change_ms = now_ms;
    }
    p->last_diff_to_ocr = p->have_ocr ? area_diff(p, thumb, p->ocr, w, h) : 0xFFFFFFFFu;
    if (p->last_diff_to_ocr < need) p->differs_since_ms = 0;
    else if (p->differs_since_ms == 0) p->differs_since_ms = now_ms;
    memcpy(p->last, thumb, n);
    p->w = w;
    p->h = h;
    p->have_last = true;
    p->last_poll_ms = now_ms;

    if (p->have_ocr && p->last_diff_to_ocr < need) return SAFIR_PRESCAN_NONE; /* same text as cached */
    /* Still typing out / animating; an animation that never stops gets scanned after a while. */
    const bool still = p->stable_polls >= SAFIR_PRESCAN_STILL_POLLS;
    if (!still && (p->differs_since_ms == 0 || now_ms - p->differs_since_ms < SAFIR_PRESCAN_SETTLE_MS))
        return SAFIR_PRESCAN_NONE;
    /* min_gap_ms holds back screens that never stop moving. A new picture that has come to
     * rest is read after at most SAFIR_PRESCAN_STILL_GAP_MS (console 2026-11-24: a scan of
     * the blank transition found no text, and the line that followed half a second later
     * waited behind a 5 s gap, so opening Safir scanned it again). */
    uint32_t gap = min_gap_ms;
    if (still) {
        const unsigned k = p->empty_streak > 1 ? (p->empty_streak - 1u > 3u ? 3u : p->empty_streak - 1u) : 0u;
        const uint32_t still_gap = SAFIR_PRESCAN_STILL_GAP_MS << k;
        if (gap > still_gap) gap = still_gap;
    }
    if (p->have_ocr && now_ms - p->last_ocr_ms < gap) return SAFIR_PRESCAN_NONE;
    return SAFIR_PRESCAN_RUN_OCR;
}

void safir_prescan_mark_ocr(SafirPrescan *p, uint64_t now_ms) {
    if (!p || !p->have_last) return;
    memcpy(p->ocr, p->last, (size_t)p->w * p->h);
    p->have_ocr = true;
    p->last_ocr_ms = now_ms;
    p->last_diff_to_ocr = 0;
    p->differs_since_ms = 0;
}

void safir_prescan_note_result(SafirPrescan *p, bool found_text) {
    if (!p) return;
    if (found_text) p->empty_streak = 0;
    else if (p->empty_streak < 255) p->empty_streak++;
}

bool safir_prescan_cache_valid(const SafirPrescan *p, uint64_t now_ms, uint32_t max_age_ms) {
    if (!p || !p->have_ocr || !p->have_last) return false;
    if (now_ms < p->last_poll_ms || now_ms - p->last_poll_ms > max_age_ms) return false;
    return p->last_diff_to_ocr < safir_prescan_change_cells(area_cells(p, p->w, p->h));
}

uint32_t safir_prescan_interval_ms(const SafirPrescan *p, uint64_t now_ms) {
    if (!p || !p->have_last) return 300;
    return now_ms - p->last_change_ms > 60000u ? 1000u : 300u;
}
