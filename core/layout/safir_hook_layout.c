/*
 * core/layout/safir_hook_layout.c: hooked text on the game's own glyphs
 * (include/safir_hook_layout.h).
 *
 * Fit: every OCR line is matched against the hooked rows (greedy in-order character match);
 * a matched OCR glyph gives a sample "hook column k, row r sits at screen centre (cx, cy)".
 * Pitch and line height are medians of the slopes between samples, the origin the median of
 * the residuals, so a few misread or missing glyphs do not move the grid.
 */
#include "safir_hook_layout.h"

#include <stdio.h>
#include <string.h>

#define MAX_SAMPLES 512
#define MAX_ROWS 64

typedef struct { int16_t start, len; } Row;

/* The game's rows: split at '\n', empty rows dropped. */
static int split_rows(const uint32_t *cps, size_t n, Row *rows, int cap) {
    int nr = 0;
    size_t i = 0;
    while (i <= n && nr < cap) {
        size_t e = i;
        while (e < n && cps[e] != '\n') ++e;
        if (e > i && i < 32768) {
            rows[nr].start = (int16_t)i;
            rows[nr].len = (int16_t)((e - i) > 32767 ? 32767 : (e - i));
            nr++;
        }
        i = e + 1;
    }
    return nr;
}

static void isort(int32_t *v, int n) {
    for (int i = 1; i < n; ++i) {
        int32_t x = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; --j; }
        v[j + 1] = x;
    }
}
static int32_t median(int32_t *v, int n) {
    isort(v, n);
    return v[n / 2];
}

static int hangs(uint32_t c) {
    static const uint32_t k[] = { 0x3001, 0x3002, 0xFF0C, 0xFF0E, 0x300D, 0x300F, 0xFF09, 0x3011, 0x3009, 0x300B,
                                  0xFF01, 0xFF1F, 0x2026, 0x2025 };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i)
        if (c == k[i]) return 1;
    return 0;
}

int safir_hook_geo_fit(const SafirOcrResult *ocr, const uint32_t *cps, size_t n, SafirRect region,
                       SafirHookGeo *geo) {
    static Row rows[MAX_ROWS];
    /* samples: hook column, row; screen centre x, y (x16 for x) */
    static int32_t sk[MAX_SAMPLES], sr[MAX_SAMPLES], sx16[MAX_SAMPLES], sy[MAX_SAMPLES], sh[MAX_SAMPLES];
    static int32_t tmp[MAX_SAMPLES];
    if (!ocr || !cps || n == 0 || !geo) return 0;
    const int nr = split_rows(cps, n, rows, MAX_ROWS);
    if (nr == 0) return 0;
    int ns = 0;
    int line_first[SAFIR_MAX_LINES_PER_BOX], line_n[SAFIR_MAX_LINES_PER_BOX], nl = 0;
    for (unsigned l = 0; l < ocr->line_count && l < SAFIR_MAX_LINES_PER_BOX; ++l) {
        const SafirTextLine *tl = &ocr->lines[l];
        if (tl->char_count < 2) continue;
        /* The hook row this OCR line matches best. */
        int best_r = -1, best_m = 0;
        for (int r = 0; r < nr; ++r) {
            int p = 0, m = 0;
            for (unsigned c = 0; c < tl->char_count; ++c) {
                for (int q = p; q < rows[r].len && q < p + 4; ++q)
                    if (cps[rows[r].start + q] == tl->chars[c].codepoint) { m++; p = q + 1; break; }
            }
            if (m > best_m) { best_m = m; best_r = r; }
        }
        if (best_r < 0 || best_m * 10 < (int)tl->char_count * 6 || best_m < 2) continue;
        const int first = ns;
        int p = 0;
        for (unsigned c = 0; c < tl->char_count && ns < MAX_SAMPLES; ++c) {
            const Row *rw = &rows[best_r];
            for (int q = p; q < rw->len && q < p + 4; ++q) {
                if (cps[rw->start + q] != tl->chars[c].codepoint) continue;
                const SafirRect b = tl->chars[c].screen_box;
                sk[ns] = q;
                sr[ns] = best_r;
                sx16[ns] = (int32_t)b.x * 16 + (int32_t)b.w * 8;
                sy[ns] = (int32_t)b.y + (int32_t)b.h / 2;
                sh[ns] = b.h;
                ns++;
                p = q + 1;
                break;
            }
        }
        if (nl < SAFIR_MAX_LINES_PER_BOX) { line_first[nl] = first; line_n[nl] = ns - first; nl++; }
    }
    if (ns < 3) return 0;

    /* Pitch: slopes between samples of one line half a line apart (long baselines: a pixel of
     * box jitter moves the slope by little). */
    int nt = 0;
    for (int l = 0; l < nl; ++l) {
        const int a0 = line_first[l], cnt = line_n[l];
        const int gap = cnt >= 4 ? cnt / 2 : 1;
        for (int i = 0; i + gap < cnt && nt < MAX_SAMPLES; ++i) {
            const int dk = sk[a0 + i + gap] - sk[a0 + i];
            if (dk > 0) tmp[nt++] = (sx16[a0 + i + gap] - sx16[a0 + i]) / dk;
        }
    }
    if (nt == 0) return 0;
    const int32_t pitch16 = median(tmp, nt);
    if (pitch16 < 8 * 16 || pitch16 > 120 * 16) return 0;

    /* Line height: slopes between rows (one sample per line: its centre y). */
    int32_t line_h = 0;
    nt = 0;
    for (int a = 0; a < nl; ++a)
        for (int b = a + 1; b < nl; ++b) {
            if (line_n[a] == 0 || line_n[b] == 0) continue;
            const int dr = sr[line_first[b]] - sr[line_first[a]];
            if (dr != 0 && nt < MAX_SAMPLES) tmp[nt++] = (sy[line_first[b]] - sy[line_first[a]]) / dr;
        }
    if (nt > 0) line_h = median(tmp, nt);
    if (line_h <= 0) line_h = pitch16 * 3 / 32; /* one row seen: 1.5 glyphs, refined by a later scan */

    for (int i = 0; i < ns; ++i) tmp[i] = sx16[i] - (sk[i] * 2 + 1) * pitch16 / 2;
    const int32_t x0 = median(tmp, ns) / 16;
    for (int i = 0; i < ns; ++i) tmp[i] = sy[i] - sr[i] * line_h;
    const int32_t y0 = median(tmp, ns);
    for (int i = 0; i < ns; ++i) tmp[i] = sh[i];
    int32_t char_h = median(tmp, ns);
    if (char_h < 8) char_h = pitch16 / 16;

    int32_t cols = 0;
    for (int r = 0; r < nr; ++r)
        if (rows[r].len > cols) cols = rows[r].len;
    const int32_t right = (region.x > 0 || region.w < SAFIR_SCREEN_WIDTH) ? (int32_t)region.x + region.w
                                                                           : SAFIR_SCREEN_WIDTH - x0;
    const int32_t by_width = (right - x0) * 16 / pitch16;
    if (by_width > cols) cols = by_width;
    if (cols < 1 || cols > SAFIR_MAX_CHARS_PER_LINE) cols = SAFIR_MAX_CHARS_PER_LINE;
    if (x0 < 0 || x0 >= SAFIR_SCREEN_WIDTH || y0 < 0 || y0 >= SAFIR_SCREEN_HEIGHT) return 0;

    geo->x0 = (int16_t)x0;
    geo->y0 = (int16_t)y0;
    geo->pitch16 = (int16_t)pitch16;
    geo->line_h = (int16_t)line_h;
    geo->char_h = (int16_t)char_h;
    geo->cols = (int16_t)cols;
    return 1;
}

unsigned safir_hook_geo_layout(const SafirHookGeo *geo, const uint32_t *cps, size_t n, SafirOcrResult *res) {
    static Row rows[MAX_ROWS];
    static Row out[MAX_ROWS];
    if (!geo || !cps || !res || geo->pitch16 <= 0 || geo->cols <= 0) return 0;
    memset(res, 0, sizeof(*res));
    const int nr = split_rows(cps, n, rows, MAX_ROWS);
    int no = 0;
    for (int r = 0; r < nr; ++r) { /* wrap rows longer than the textbox; punctuation hangs */
        int s = rows[r].start, left = rows[r].len;
        while (left > 0 && no < MAX_ROWS) {
            int take = left < geo->cols ? left : geo->cols;
            if (take < left && hangs(cps[s + take])) take++;
            out[no].start = (int16_t)s;
            out[no].len = (int16_t)take;
            no++;
            s += take;
            left -= take;
        }
    }
    const int first = no > SAFIR_MAX_LINES_PER_BOX ? no - SAFIR_MAX_LINES_PER_BOX : 0;
    unsigned lines = 0;
    for (int r = first; r < no; ++r) {
        SafirTextLine *tl = &res->lines[lines];
        const int32_t cy = geo->y0 + (int32_t)(r - first) * geo->line_h;
        int32_t y = cy - geo->char_h / 2;
        if (y < 0) y = 0;
        if (y + geo->char_h > SAFIR_SCREEN_HEIGHT) break;
        for (int k = 0; k < out[r].len && k < SAFIR_MAX_CHARS_PER_LINE; ++k) {
            const int32_t x = geo->x0 + k * geo->pitch16 / 16;
            const int32_t w = geo->pitch16 / 16;
            if (x < 0 || x + w > SAFIR_SCREEN_WIDTH) break;
            SafirCharBox *c = &tl->chars[tl->char_count++];
            c->codepoint = cps[out[r].start + k];
            c->screen_box = safir_rect_make((uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)geo->char_h);
            c->confidence = 1.0f;
        }
        lines++;
    }
    res->line_count = (uint16_t)lines;
    return lines;
}

int safir_hook_geo_format(uint64_t title, const SafirHookGeo *geo, char *out, size_t cap) {
    const int n = snprintf(out, cap, "%016llX %d %d %d %d %d %d", (unsigned long long)title, geo->x0, geo->y0,
                           geo->pitch16, geo->line_h, geo->char_h, geo->cols);
    return n > 0 && (size_t)n < cap;
}

int safir_hook_geo_parse(const char *line, uint64_t title, SafirHookGeo *geo) {
    unsigned long long t = 0;
    int v[6];
    if (sscanf(line, "%16llx %d %d %d %d %d %d", &t, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 7) return 0;
    if (t != title || v[2] <= 0 || v[3] <= 0 || v[4] <= 0 || v[5] <= 0) return 0;
    geo->x0 = (int16_t)v[0];
    geo->y0 = (int16_t)v[1];
    geo->pitch16 = (int16_t)v[2];
    geo->line_h = (int16_t)v[3];
    geo->char_h = (int16_t)v[4];
    geo->cols = (int16_t)v[5];
    return 1;
}
