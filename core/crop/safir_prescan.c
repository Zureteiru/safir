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
            rc = pjpeg_decode_mcu();
            if (rc == PJPG_NO_MORE_BLOCKS) goto done;
            if (rc != 0) return SAFIR_JPEG_E_DECODE_BASE - (int)rc;
            const uint32_t col0 = (uint32_t)mx * mcu_bw;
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

uint32_t safir_prescan_change_cells(size_t n) {
    uint32_t c = (uint32_t)(n / 400u);
    return c < 12u ? 12u : c;
}

SafirPrescanAction safir_prescan_step(SafirPrescan *p, const uint8_t *thumb, uint16_t w, uint16_t h, uint64_t now_ms,
                                      uint32_t min_gap_ms) {
    if (!p || !thumb || w == 0 || h == 0 || (size_t)w * h > SAFIR_THUMB_MAX) return SAFIR_PRESCAN_NONE;
    const size_t n = (size_t)w * h;
    if (p->have_last && (p->w != w || p->h != h)) { /* textbox changed: start over */
        p->have_last = p->have_ocr = false;
        p->stable_polls = 0;
    }
    const uint32_t need = safir_prescan_change_cells(n);
    /* "Still": at most a blinking cursor's worth of cells moved since the last poll. */
    const uint32_t noise = need / 3u;
    p->last_diff_to_prev = p->have_last ? safir_thumb_diff(thumb, p->last, n, PRESCAN_CELL_THR) : 0xFFFFFFFFu;
    if (p->have_last && p->last_diff_to_prev <= noise) {
        if (p->stable_polls < 255) p->stable_polls++;
    } else {
        p->stable_polls = 0;
        p->last_change_ms = now_ms;
    }
    p->last_diff_to_ocr = p->have_ocr ? safir_thumb_diff(thumb, p->ocr, n, PRESCAN_CELL_THR) : 0xFFFFFFFFu;
    memcpy(p->last, thumb, n);
    p->w = w;
    p->h = h;
    p->have_last = true;
    p->last_poll_ms = now_ms;

    if (p->stable_polls < 1) return SAFIR_PRESCAN_NONE;            /* still typing out / animating */
    if (p->have_ocr && p->last_diff_to_ocr < need) return SAFIR_PRESCAN_NONE; /* same text as cached */
    if (p->have_ocr && now_ms - p->last_ocr_ms < min_gap_ms) return SAFIR_PRESCAN_NONE;
    return SAFIR_PRESCAN_RUN_OCR;
}

void safir_prescan_mark_ocr(SafirPrescan *p, uint64_t now_ms) {
    if (!p || !p->have_last) return;
    memcpy(p->ocr, p->last, (size_t)p->w * p->h);
    p->have_ocr = true;
    p->last_ocr_ms = now_ms;
    p->last_diff_to_ocr = 0;
}

bool safir_prescan_cache_valid(const SafirPrescan *p, uint64_t now_ms, uint32_t max_age_ms) {
    if (!p || !p->have_ocr || !p->have_last) return false;
    if (now_ms < p->last_poll_ms || now_ms - p->last_poll_ms > max_age_ms) return false;
    return p->last_diff_to_ocr < safir_prescan_change_cells((size_t)p->w * p->h);
}

uint32_t safir_prescan_interval_ms(const SafirPrescan *p, uint64_t now_ms) {
    if (!p || !p->have_last) return 300;
    return now_ms - p->last_change_ms > 60000u ? 1000u : 300u;
}
