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

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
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

static int in_set(uint32_t c, const uint32_t *set, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (c == set[i]) return 1;
    return 0;
}

static int is_comma_period(uint32_t c) {
    static const uint32_t comma_period[] = { 0x3001, 0x3002, 0xFF0C, 0xFF0E, 0x002E, 0x002C };
    return in_set(c, comma_period, sizeof(comma_period) / sizeof(comma_period[0]));
}

/* Glyph advance weight in 1/32 of a full kanji em for proportional Japanese VN fonts (Kanon).
 * full_cp=1 uses full-width spacing for uncompressed commas/periods on non-wrapped rows. */
static int prop_weight32(uint32_t c, int full_cp) {
    static const uint32_t brackets[] = { 0x300C, 0x300D, 0x300E, 0x300F, 0xFF08, 0xFF09, 0x0028, 0x0029, 0x005B, 0x005D,
                                         0x3010, 0x3011, 0x3008, 0x3009, 0x300A, 0x300B, 0xFF3B, 0xFF3D, 0xFF5B, 0xFF5D };
    static const uint32_t mid_punct[] = { 0x30FB, 0xFF1A, 0xFF1B, 0xFF01, 0xFF1F, 0x0021, 0x003F,
                                          0x2026, 0x2025, 0x30FC, 0xFF5E, 0x301C, 0x2015, 0x2014 };
    static const uint32_t small_kana[] = { 0x3041, 0x3043, 0x3045, 0x3047, 0x3049, 0x3063, 0x3083, 0x3085,
                                           0x3087, 0x308E, 0x30A1, 0x30A3, 0x30A5, 0x30A7, 0x30A9, 0x30C3,
                                           0x30E3, 0x30E5, 0x30E7, 0x30EE, 0x30F5, 0x30F6 };
    if (c == ' ') return 10;
    if (c == 0x3000) return 26;
    if (c > 0x20 && c < 0x7F) return 18;
    if (in_set(c, brackets, sizeof(brackets) / sizeof(brackets[0]))) return 16;
    if (is_comma_period(c)) return full_cp ? 30 : 22;
    if (in_set(c, mid_punct, sizeof(mid_punct) / sizeof(mid_punct[0]))) return 26;
    if (in_set(c, small_kana, sizeof(small_kana) / sizeof(small_kana[0]))) return 28;
    if (c >= 0x3040 && c <= 0x30FF) return 30;
    return 32;
}

static int32_t prop_adv16(int32_t pitch16, uint32_t c, int full_cp) {
    return (pitch16 * prop_weight32(c, full_cp) + 16) / 32;
}

static int ink_class(uint32_t c);

int safir_hook_geo_fit(const SafirOcrResult *ocr, const uint32_t *cps, size_t n, SafirRect region,
                       SafirHookGeo *geo) {
    static Row rows[MAX_ROWS];
    /* samples: visual column, visual row; screen centre x, y (x16 for x) */
    static int32_t sk[MAX_SAMPLES], sr[MAX_SAMPLES], sx16[MAX_SAMPLES], sy[MAX_SAMPLES], sh[MAX_SAMPLES];
    static int32_t sw32[MAX_SAMPLES], tmp[MAX_SAMPLES];
    static int16_t sq[MAX_SAMPLES], sorig[MAX_SAMPLES];
    static uint8_t srow[MAX_SAMPLES];
    static uint16_t sw_box[MAX_SAMPLES];
    static uint32_t scp[MAX_SAMPLES];
    if (!geo) return 0;
    memset(geo, 0, sizeof(*geo));
    if (!ocr || !cps || n == 0) return 0;
    const int nr = split_rows(cps, n, rows, MAX_ROWS);
    if (nr == 0) return 0;

    /* Order OCR lines top-to-bottom (left-to-right on the same visual row) so a single
     * wrapped hook row matches its continuation lines in screen order. */
    unsigned order[SAFIR_MAX_LINES_PER_BOX];
    int32_t lcy[SAFIR_MAX_LINES_PER_BOX], lcx[SAFIR_MAX_LINES_PER_BOX], lh[SAFIR_MAX_LINES_PER_BOX];
    unsigned no = 0;
    for (unsigned l = 0; l < ocr->line_count && l < SAFIR_MAX_LINES_PER_BOX; ++l) {
        const SafirTextLine *tl = &ocr->lines[l];
        if (tl->char_count < 2) continue;
        const SafirRect b = tl->chars[0].screen_box;
        lcy[l] = (int32_t)b.y + (int32_t)b.h / 2;
        lcx[l] = (int32_t)b.x;
        lh[l] = b.h > 8 ? (int32_t)b.h : 16;
        unsigned pos = no++;
        while (pos > 0) {
            const unsigned prev = order[pos - 1];
            const int same_row = abs(lcy[l] - lcy[prev]) * 2 <= (lh[l] > lh[prev] ? lh[l] : lh[prev]);
            if (same_row ? (lcx[prev] <= lcx[l]) : (lcy[prev] <= lcy[l])) break;
            order[pos] = prev;
            --pos;
        }
        order[pos] = l;
    }

    int row_cur[MAX_ROWS], row_last_origin[MAX_ROWS];
    int row_last_cy[MAX_ROWS], row_last_h[MAX_ROWS], row_last_sr[MAX_ROWS];
    int32_t row_vis_x1[MAX_ROWS];
    uint8_t vis_wrapped[SAFIR_MAX_LINES_PER_BOX] = { 0 };
    for (int r = 0; r < nr; ++r) {
        row_cur[r] = 0;
        row_last_origin[r] = 0;
        row_last_cy[r] = -10000;
        row_last_h[r] = 16;
        row_last_sr[r] = -1;
        row_vis_x1[r] = 0;
    }

    int ns = 0, vis_row = -1, last_vis_cy = -10000, last_vis_h = 16, wrap_cols = 0;
    int32_t max_obs_x1 = 0, obs_wrap_x1 = 0;
    int line_first[SAFIR_MAX_LINES_PER_BOX], line_n[SAFIR_MAX_LINES_PER_BOX], nl = 0;
    for (unsigned oi = 0; oi < no; ++oi) {
        const unsigned l = order[oi];
        const SafirTextLine *tl = &ocr->lines[l];
        /* Best match: either start of an unmatched hook row, or continuation of a wrapped row. */
        int best_r = -1, best_start = 0, best_m = 0, best_end = 0;
        for (int r = 0; r < nr; ++r) {
            const int starts[2] = { 0, row_cur[r] };
            const int nst = (row_cur[r] > 0 && row_cur[r] < rows[r].len) ? 2 : 1;
            for (int si = 0; si < nst; ++si) {
                if (si == 0 && row_cur[r] > 0) continue;
                int p = starts[si], m = 0;
                for (unsigned c = 0; c < tl->char_count; ++c) {
                    for (int q = p; q < rows[r].len && q < p + 4; ++q)
                        if (cps[rows[r].start + q] == tl->chars[c].codepoint) { m++; p = q + 1; break; }
                }
                if (m > best_m) { best_m = m; best_r = r; best_start = starts[si]; best_end = p; }
            }
        }
        if (best_r < 0 || best_m * 10 < (int)tl->char_count * 6 || best_m < 2) continue;

        /* Same visual row as previous matched line, or next visual row down? */
        const int same_vis = (vis_row >= 0) && abs(lcy[l] - last_vis_cy) * 2 <= (lh[l] > last_vis_h ? lh[l] : last_vis_h);
        int cur_sr;
        int col_origin = 0;
        if (best_start > 0 && abs(lcy[l] - row_last_cy[best_r]) * 2 <= (lh[l] > row_last_h[best_r] ? lh[l] : row_last_h[best_r])) {
            /* Horizontal split of the same visual row: keep this visual row's hook origin. */
            cur_sr = row_last_sr[best_r];
            col_origin = row_last_origin[best_r];
        } else {
            if (!same_vis) { vis_row++; last_vis_cy = lcy[l]; last_vis_h = lh[l]; }
            cur_sr = vis_row;
            if (best_start > 0) {
                /* Wrapped continuation onto a new visual row: record visual row width delta. */
                const int delta = best_start - row_last_origin[best_r];
                if (row_vis_x1[best_r] > obs_wrap_x1) obs_wrap_x1 = row_vis_x1[best_r];
                row_vis_x1[best_r] = 0;
                row_last_origin[best_r] = best_start;
                col_origin = best_start;
                if (row_last_sr[best_r] >= 0 && row_last_sr[best_r] < SAFIR_MAX_LINES_PER_BOX)
                    vis_wrapped[row_last_sr[best_r]] = 1;
                if (delta > wrap_cols) wrap_cols = delta;
            }
        }
        if (best_end > row_cur[best_r]) row_cur[best_r] = best_end;
        row_last_cy[best_r] = lcy[l];
        row_last_h[best_r] = lh[l];
        row_last_sr[best_r] = cur_sr;

        const int first = ns;
        int p = best_start;
        for (unsigned c = 0; c < tl->char_count && ns < MAX_SAMPLES; ++c) {
            const Row *rw = &rows[best_r];
            for (int q = p; q < rw->len && q < p + 4; ++q) {
                if (cps[rw->start + q] != tl->chars[c].codepoint) continue;
                const SafirRect b = tl->chars[c].screen_box;
                sk[ns] = q - col_origin;
                sr[ns] = cur_sr;
                sx16[ns] = (int32_t)b.x * 16 + (int32_t)b.w * 8;
                sy[ns] = (int32_t)b.y + (int32_t)b.h / 2;
                sh[ns] = b.h;
                sq[ns] = (int16_t)q;
                sorig[ns] = (int16_t)col_origin;
                srow[ns] = (uint8_t)best_r;
                sw_box[ns] = b.w;
                scp[ns] = cps[rw->start + q];
                if ((int32_t)(b.x + b.w) > row_vis_x1[best_r]) row_vis_x1[best_r] = (int32_t)(b.x + b.w);
                if ((int32_t)(b.x + b.w) > max_obs_x1) max_obs_x1 = (int32_t)(b.x + b.w);
                ns++;
                p = q + 1;
                break;
            }
        }
        if (nl < SAFIR_MAX_LINES_PER_BOX) { line_first[nl] = first; line_n[nl] = ns - first; nl++; }
    }
    if (ns < 3) return 0;

    for (int i = 0; i < ns; ++i) {
        const int r = srow[i];
        const int vs = (sr[i] >= 0 && sr[i] < SAFIR_MAX_LINES_PER_BOX) ? sr[i] : 0;
        const int full_cp = !vis_wrapped[vs];
        int32_t acc = 0;
        for (int q = sorig[i]; q < sq[i]; ++q) acc += prop_weight32(cps[rows[r].start + q], full_cp);
        sw32[i] = acc + prop_weight32(scp[i], full_cp) / 2;
    }

    /* Monospace pitch and origin. */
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
    const int32_t pitch16_m = median(tmp, nt);
    if (pitch16_m < 8 * 16 || pitch16_m > 120 * 16) return 0;
    for (int i = 0; i < ns; ++i) tmp[i] = sx16[i] - (sk[i] * 2 + 1) * pitch16_m / 2;
    const int32_t x0_16_m = median(tmp, ns);

    /* Proportional full-em pitch and origin: compare box width variance and centre error. */
    int nt_p = 0;
    for (int l = 0; l < nl; ++l) {
        const int a0 = line_first[l], cnt = line_n[l];
        const int gap = cnt >= 4 ? cnt / 2 : 1;
        for (int i = 0; i + gap < cnt && nt_p < MAX_SAMPLES; ++i) {
            const int32_t dw = sw32[a0 + i + gap] - sw32[a0 + i];
            if (dw >= 32) tmp[nt_p++] = ((sx16[a0 + i + gap] - sx16[a0 + i]) * 32) / dw;
        }
    }
    int use_prop = 0;
    int32_t pitch16_p = pitch16_m, x0_16_p = x0_16_m;
    if (ns >= 6 && nt_p > 0) {
        pitch16_p = median(tmp, nt_p);
        if (pitch16_p >= 8 * 16 && pitch16_p <= 120 * 16) {
            int nn = 0;
            for (int i = 0; i < ns; ++i)
                if (ink_class(scp[i]) >= 2) tmp[nn++] = sx16[i] - (sw32[i] * pitch16_p + 16) / 32;
            if (nn < 3) {
                nn = 0;
                for (int i = 0; i < ns; ++i) tmp[nn++] = sx16[i] - (sw32[i] * pitch16_p + 16) / 32;
            }
            x0_16_p = median(tmp, nn);

            int64_t err_m_sum = 0, err_p_sum = 0;
            int ecnt = 0;
            const int non_punct = nn >= 3 ? 1 : 0;
            for (int i = 0; i < ns; ++i) {
                if (non_punct && ink_class(scp[i]) < 2) continue;
                const int32_t pm = x0_16_m + (sk[i] * 2 + 1) * pitch16_m / 2;
                const int32_t pp = x0_16_p + (sw32[i] * pitch16_p + 16) / 32;
                err_m_sum += abs(sx16[i] - pm);
                err_p_sum += abs(sx16[i] - pp);
                ecnt++;
            }
            const int32_t err_m = ecnt ? (int32_t)(err_m_sum / ecnt) : 0;
            const int32_t err_p = ecnt ? (int32_t)(err_p_sum / ecnt) : 0;

            /* VOCR uses snap_char_edges for proportional text (varying CJK glyph box widths,
             * e.g. narrow brackets/commas vs full kanji) and uniform cell widths for mono. */
            int cn = 0;
            for (int i = 0; i < ns; ++i)
                if (scp[i] >= 0x3000 && scp[i] != 0x3000 && sw_box[i] > 0) tmp[cn++] = (int32_t)sw_box[i];
            if (cn >= 6) {
                const int32_t w_med = median(tmp, cn);
                int var_n = 0, narrow_punct = 0;
                for (int i = 0; i < ns; ++i) {
                    if (scp[i] < 0x3000 || scp[i] == 0x3000 || sw_box[i] == 0) continue;
                    const int32_t d = abs((int32_t)sw_box[i] - w_med);
                    if (d * 5 > w_med && d >= 5) var_n++;
                    if (prop_weight32(scp[i], 0) <= 22 && (int32_t)sw_box[i] * 4 < w_med * 3) narrow_punct = 1;
                }
                if ((var_n >= 2 && narrow_punct) || (var_n * 4 >= cn && err_p <= err_m + 24) ||
                    (err_p * 10 < err_m * 8 && (err_m - err_p) >= 24))
                    use_prop = 1;
            }
        }
    }

    const int32_t pitch16 = use_prop ? pitch16_p : pitch16_m;
    const int32_t x0 = (use_prop ? x0_16_p : x0_16_m) / 16;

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

    for (int i = 0; i < ns; ++i) tmp[i] = sy[i] - sr[i] * line_h;
    const int32_t y0 = median(tmp, ns);
    for (int i = 0; i < ns; ++i) tmp[i] = sh[i];
    int32_t char_h = median(tmp, ns);
    if (char_h < 8) char_h = pitch16 / 16;

    const int32_t reg_r = (region.x > 0 || region.w < SAFIR_SCREEN_WIDTH) ? (int32_t)region.x + region.w
                                                                         : SAFIR_SCREEN_WIDTH - x0;
    int32_t usable_r = reg_r;
    if (x0 > 64 && x0 < SAFIR_SCREEN_WIDTH / 3) {
        const int32_t sym_r = SAFIR_SCREEN_WIDTH - x0;
        if (sym_r < usable_r) usable_r = sym_r;
    }
    if (max_obs_x1 > usable_r) usable_r = max_obs_x1;

    int32_t cols = 0;
    int32_t wrap_w = 0;
    if (use_prop) {
        if (wrap_cols > 0) {
            cols = wrap_cols;
            wrap_w = (obs_wrap_x1 > x0 + 100) ? (obs_wrap_x1 - x0 + 4) : (usable_r - x0);
        } else {
            wrap_w = usable_r - x0;
            cols = wrap_w * 16 / pitch16;
        }
        if (wrap_w < 200) wrap_w = 200;
        if (wrap_w > SAFIR_SCREEN_WIDTH - x0) wrap_w = SAFIR_SCREEN_WIDTH - x0;
    } else if (wrap_cols > 0) {
        /* Game-wrapped line observed directly: trust its actual column count rather than
         * inflating to the games.ini scan region width. */
        cols = wrap_cols;
    } else {
        for (int r = 0; r < nr; ++r)
            if (rows[r].len > cols) cols = rows[r].len;
        const int32_t by_width = (usable_r - x0) * 16 / pitch16;
        if (by_width > cols) cols = by_width;
    }
    if (cols < 1 || cols > SAFIR_MAX_CHARS_PER_LINE) cols = SAFIR_MAX_CHARS_PER_LINE;
    if (x0 < 0 || x0 >= SAFIR_SCREEN_WIDTH || y0 < 0 || y0 >= SAFIR_SCREEN_HEIGHT) return 0;

    geo->x0 = (int16_t)x0;
    geo->y0 = (int16_t)y0;
    geo->pitch16 = (int16_t)pitch16;
    geo->line_h = (int16_t)line_h;
    geo->char_h = (int16_t)char_h;
    geo->cols = (int16_t)cols;
    geo->wrap_w = (int16_t)wrap_w;
    return 1;
}

unsigned safir_hook_geo_layout(const SafirHookGeo *geo, const uint32_t *cps, size_t n, SafirOcrResult *res) {
    static Row rows[MAX_ROWS];
    static Row out[MAX_ROWS];
    static uint8_t wrapped_here[MAX_ROWS];
    static uint8_t row_hung[MAX_ROWS];
    if (!geo || !cps || !res || geo->pitch16 <= 0 || geo->cols <= 0) return 0;
    memset(res, 0, sizeof(*res));
    const int nr = split_rows(cps, n, rows, MAX_ROWS);
    int no = 0;
    if (geo->wrap_w > 0) {
        const int32_t limit16 = (int32_t)geo->wrap_w * 16;
        for (int r = 0; r < nr; ++r) {
            int s = rows[r].start, left = rows[r].len;
            while (left > 0 && no < MAX_ROWS) {
                int32_t acc16 = 0;
                int take = 0;
                uint8_t hung = 0;
                while (take < left && take < SAFIR_MAX_CHARS_PER_LINE) {
                    const int32_t adv = prop_adv16(geo->pitch16, cps[s + take], 0);
                    if (take > 0 && acc16 + adv > limit16) break;
                    acc16 += adv;
                    take++;
                }
                if (take < left && take < SAFIR_MAX_CHARS_PER_LINE && hangs(cps[s + take])) {
                    const int32_t hadv = prop_adv16(geo->pitch16, cps[s + take], 0);
                    if (geo->x0 + (acc16 + hadv) / 16 <= SAFIR_SCREEN_WIDTH && acc16 + hadv <= limit16 + geo->pitch16) {
                        acc16 += hadv;
                        take++;
                        hung = 1;
                    }
                }
                out[no].start = (int16_t)s;
                out[no].len = (int16_t)take;
                wrapped_here[no] = (take < left) ? 1 : 0;
                row_hung[no] = hung;
                no++;
                s += take;
                left -= take;
            }
        }
    } else {
        for (int r = 0; r < nr; ++r) { /* wrap rows longer than the textbox; punctuation hangs */
            int s = rows[r].start, left = rows[r].len;
            while (left > 0 && no < MAX_ROWS) {
                int take = left < geo->cols ? left : geo->cols;
                if (take < left && hangs(cps[s + take])) take++;
                out[no].start = (int16_t)s;
                out[no].len = (int16_t)take;
                wrapped_here[no] = 0;
                row_hung[no] = 0;
                no++;
                s += take;
                left -= take;
            }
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
        if (geo->wrap_w > 0) {
            const int32_t limit16 = (int32_t)geo->wrap_w * 16;
            if (wrapped_here[r]) {
                int nlen = out[r].len;
                if (nlen > SAFIR_MAX_CHARS_PER_LINE) nlen = SAFIR_MAX_CHARS_PER_LINE;
                const int body_n = (row_hung[r] && nlen > 0) ? (nlen - 1) : nlen;
                int32_t non_p16 = 0;
                int punct_cnt = 0;
                for (int k = 0; k < body_n; ++k) {
                    const uint32_t cp = cps[out[r].start + k];
                    if (is_comma_period(cp)) punct_cnt++;
                    else non_p16 += prop_adv16(geo->pitch16, cp, 0);
                }
                int32_t punct_adv16 = (geo->pitch16 * 22 + 16) / 32;
                if (punct_cnt > 0) {
                    const int32_t lo16 = (geo->pitch16 * 22 + 16) / 32;
                    const int32_t hi16 = (geo->pitch16 * 36 + 16) / 32;
                    int32_t pa = (limit16 - non_p16) / punct_cnt;
                    if (pa < lo16) pa = lo16;
                    if (pa > hi16) pa = hi16;
                    punct_adv16 = pa;
                }
                int32_t body_acc16 = 0;
                for (int k = 0; k < body_n; ++k) {
                    const uint32_t cp = cps[out[r].start + k];
                    body_acc16 += is_comma_period(cp) ? punct_adv16 : prop_adv16(geo->pitch16, cp, 0);
                }
                const int32_t target16 =
                    (body_acc16 > 0 && body_acc16 < limit16 && body_acc16 * 100 >= limit16 * 85) ? limit16 : body_acc16;
                int32_t ax = 0;
                for (int k = 0; k < body_n; ++k) {
                    const uint32_t cp = cps[out[r].start + k];
                    const int32_t adv = is_comma_period(cp) ? punct_adv16 : prop_adv16(geo->pitch16, cp, 0);
                    const int32_t x = geo->x0 + (body_acc16 > 0 ? (int32_t)((int64_t)ax * target16 / body_acc16) / 16 : 0);
                    const int32_t x1 =
                        geo->x0 + (body_acc16 > 0 ? (int32_t)((int64_t)(ax + adv) * target16 / body_acc16) / 16 : 2);
                    const int32_t w = (x1 - x) >= 2 ? (x1 - x) : 2;
                    if (x < 0 || x + w > SAFIR_SCREEN_WIDTH) break;
                    SafirCharBox *c = &tl->chars[tl->char_count++];
                    c->codepoint = cp;
                    c->screen_box = safir_rect_make((uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)geo->char_h);
                    c->confidence = 1.0f;
                    ax += adv;
                }
                if (row_hung[r] && tl->char_count == (uint16_t)body_n && tl->char_count < SAFIR_MAX_CHARS_PER_LINE) {
                    const uint32_t cp = cps[out[r].start + body_n];
                    const int32_t hadv = prop_adv16(geo->pitch16, cp, 0);
                    const int32_t hx = geo->x0 + target16 / 16;
                    const int32_t hx1 = geo->x0 + (target16 + hadv) / 16;
                    const int32_t hw = (hx1 - hx) >= 2 ? (hx1 - hx) : 2;
                    if (hx >= 0 && hx + hw <= SAFIR_SCREEN_WIDTH) {
                        SafirCharBox *c = &tl->chars[tl->char_count++];
                        c->codepoint = cp;
                        c->screen_box = safir_rect_make((uint16_t)hx, (uint16_t)y, (uint16_t)hw, (uint16_t)geo->char_h);
                        c->confidence = 1.0f;
                    }
                }
            } else {
                int full_cp = 1;
                int32_t acc16 = 0;
                for (int k = 0; k < out[r].len && k < SAFIR_MAX_CHARS_PER_LINE; ++k)
                    acc16 += prop_adv16(geo->pitch16, cps[out[r].start + k], full_cp);
                if (acc16 > limit16 + 16 * 16) {
                    full_cp = 0;
                    acc16 = 0;
                    for (int k = 0; k < out[r].len && k < SAFIR_MAX_CHARS_PER_LINE; ++k)
                        acc16 += prop_adv16(geo->pitch16, cps[out[r].start + k], 0);
                }
                int32_t ax = 0;
                for (int k = 0; k < out[r].len && k < SAFIR_MAX_CHARS_PER_LINE; ++k) {
                    const uint32_t cp = cps[out[r].start + k];
                    const int32_t adv = prop_adv16(geo->pitch16, cp, full_cp);
                    const int32_t x = geo->x0 + ax / 16;
                    const int32_t x1 = geo->x0 + (ax + adv) / 16;
                    const int32_t w = (x1 - x) >= 2 ? (x1 - x) : 2;
                    if (x < 0 || x + w > SAFIR_SCREEN_WIDTH) break;
                    SafirCharBox *c = &tl->chars[tl->char_count++];
                    c->codepoint = cp;
                    c->screen_box = safir_rect_make((uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)geo->char_h);
                    c->confidence = 1.0f;
                    ax += adv;
                }
            }
        } else {
            for (int k = 0; k < out[r].len && k < SAFIR_MAX_CHARS_PER_LINE; ++k) {
                const int32_t x = geo->x0 + k * geo->pitch16 / 16;
                const int32_t w = geo->pitch16 / 16;
                if (x < 0 || x + w > SAFIR_SCREEN_WIDTH) break;
                SafirCharBox *c = &tl->chars[tl->char_count++];
                c->codepoint = cps[out[r].start + k];
                c->screen_box = safir_rect_make((uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)geo->char_h);
                c->confidence = 1.0f;
            }
        }
        lines++;
    }
    res->line_count = (uint16_t)lines;
    return lines;
}

int safir_hook_geo_same(const SafirHookGeo *a, const SafirHookGeo *b) {
    if (!a || !b) return 0;
    const int dx = a->x0 - b->x0, dy = a->y0 - b->y0, dp = a->pitch16 - b->pitch16;
    return dx >= -24 && dx <= 24 && dy >= -12 && dy <= 12 && dp >= -48 && dp <= 48;
}

/* Expected ink of a character: 0 none, 1 punctuation, 2 kana, 3 kanji and the rest. */
static int ink_class(uint32_t c) {
    static const uint32_t punct[] = { 0x3001, 0x3002, 0xFF0C, 0xFF0E, 0x30FB, 0x2026, 0x2025, 0x300C, 0x300D, 0x300E,
                                      0x300F, 0xFF08, 0xFF09, 0x0028, 0x0029, 0xFF01, 0xFF1F, 0x2015, 0x2014, 0x30FC,
                                      0xFF5E, 0x301C, 0x002E, 0x002C, 0x0021, 0x003F };
    if (c == 0x20 || c == 0x3000 || c == 0) return 0;
    for (size_t i = 0; i < sizeof(punct) / sizeof(punct[0]); ++i)
        if (c == punct[i]) return 1;
    if (c >= 0x3040 && c <= 0x30FF) return 2;
    return 3;
}

/* The cells to check: every laid-out glyph, then up to two empty cells after each row. */
typedef struct { SafirRect box; int cls, tail; } Cell; /* tail: 1, 2 = first, second empty cell after a row */
#define MAX_CELLS 256 /* a textbox holds far fewer; more cells add nothing */
static Cell s_cells[MAX_CELLS];

static int geo_cells(const SafirHookGeo *geo, const uint32_t *cps, size_t n, SafirOcrResult *work, Cell *cells,
                     int cap) {
    const unsigned rows = safir_hook_geo_layout(geo, cps, n, work);
    const int w = geo->pitch16 / 16;
    int nc = 0;
    for (unsigned r = 0; r < rows; ++r) {
        const SafirTextLine *tl = &work->lines[r];
        for (unsigned k = 0; k < tl->char_count && nc < cap; ++k) {
            cells[nc].box = tl->chars[k].screen_box;
            cells[nc].cls = ink_class(tl->chars[k].codepoint);
            cells[nc].tail = 0;
            nc++;
        }
        if (tl->char_count == 0) continue;
        const SafirRect last = tl->chars[tl->char_count - 1].screen_box;
        const int32_t row_right =
            geo->wrap_w > 0 ? (int32_t)geo->x0 + geo->wrap_w : (int32_t)geo->x0 + (int32_t)geo->cols * w;
        const int32_t lx1 = (int32_t)last.x + (int32_t)last.w;
        for (int e = 1; e <= 2 && nc < cap; ++e) {
            const int32_t x = lx1 + (e - 1) * w;
            if (x < 0 || x + w > row_right || x + w > SAFIR_SCREEN_WIDTH) break;
            cells[nc].box = safir_rect_make((uint16_t)x, last.y, (uint16_t)w, last.h);
            cells[nc].cls = 0;
            cells[nc].tail = e;
            nc++;
        }
    }
    return nc;
}

SafirRect safir_hook_geo_band(const SafirHookGeo *geo, const uint32_t *cps, size_t n, SafirOcrResult *work) {
    Cell *cells = s_cells;
    SafirRect none = { 0, 0, 0, 0 };
    if (!geo || !cps || n == 0 || !work || geo->pitch16 <= 0 || geo->cols <= 0) return none;
    const int nc = geo_cells(geo, cps, n, work, cells, MAX_CELLS);
    int32_t x0 = SAFIR_SCREEN_WIDTH, y0 = SAFIR_SCREEN_HEIGHT, x1 = 0, y1 = 0;
    for (int i = 0; i < nc; ++i) {
        const SafirRect b = cells[i].box;
        if (b.x < x0) x0 = b.x;
        if (b.y < y0) y0 = b.y;
        if (b.x + b.w > x1) x1 = b.x + b.w;
        if (b.y + b.h > y1) y1 = b.y + b.h;
    }
    if (geo->wrap_w > 0 && x1 > x0) {
        int32_t pad_x = geo->pitch16 / 16;
        if (pad_x > 32) pad_x = 32;
        if (pad_x < 8) pad_x = 8;
        x0 = x0 > pad_x ? x0 - pad_x : 0;
        x1 = x1 + pad_x;
    }
    x0 &= ~1;
    y0 &= ~1;
    x1 = (x1 + 1) & ~1;
    y1 = (y1 + 1) & ~1;
    if (x1 > SAFIR_SCREEN_WIDTH) x1 = SAFIR_SCREEN_WIDTH;
    if (y1 > SAFIR_SCREEN_HEIGHT) y1 = SAFIR_SCREEN_HEIGHT;
    if (x1 <= x0 || y1 <= y0) return none;
    return safir_rect_make((uint16_t)x0, (uint16_t)y0, (uint16_t)(x1 - x0), (uint16_t)(y1 - y0));
}

/* Ink = the share of neighbour pixel pairs that differ by more than this: glyph strokes are
 * crisp; a busy background behind a see-through textbox is dimmed and soft, and the mean
 * difference there drowned the text (RPG fixtures). */
enum { kEdge = 40 };

int safir_hook_geo_scale(const SafirHookGeo *geo) { return geo && geo->pitch16 < 24 * 16 ? 1 : 2; }

static int cell_edge_density(const uint8_t *gray, int gw, int gh, SafirRect band, int sc, SafirRect b, float *out) {
    /* Measured glyph heights can be the OCR line box (two rows in a tight textbox): at
     * most a glyph's width plus a tenth, centred. */
    const int max_h = b.w * 11 / 10 + 2;
    if (b.h > max_h) {
        b.y = (uint16_t)(b.y + (b.h - max_h) / 2);
        b.h = (uint16_t)max_h;
    }
    const int cx0 = ((int)b.x + (int)b.w / 8 - (int)band.x) / sc;
    const int cy0 = ((int)b.y + (int)b.h / 8 - (int)band.y) / sc;
    const int cx1 = ((int)b.x + (int)b.w - (int)b.w / 8 - (int)band.x) / sc;
    const int cy1 = ((int)b.y + (int)b.h - (int)b.h / 8 - (int)band.y) / sc;
    if (cx0 < 0 || cy0 < 0 || cx1 > gw || cy1 > gh || cx1 - cx0 < 2 || cy1 - cy0 < 2) return 0;
    uint32_t sum = 0, cnt = 0;
    for (int y = cy0; y < cy1; ++y) {
        const uint8_t *row = gray + (size_t)y * gw;
        for (int x = cx0; x < cx1; ++x) {
            if (x + 1 < cx1) { sum += abs((int)row[x + 1] - (int)row[x]) > kEdge; cnt++; }
            if (y + 1 < cy1) { sum += abs((int)row[x + gw] - (int)row[x]) > kEdge; cnt++; }
        }
    }
    *out = cnt ? (float)sum / (float)cnt : 0.0f;
    return 1;
}

static int score_at_pitch(const SafirHookGeo *geo, const uint32_t *cps, size_t n, const uint8_t *gray, SafirRect band,
                          int sc, SafirOcrResult *work, int *cells_used) {
    static float ink[MAX_CELLS], bw[MAX_CELLS];
    static uint8_t cls_arr[MAX_CELLS];
    const int gw = (band.w + sc - 1) / sc, gh = (band.h + sc - 1) / sc;
    const unsigned rows = safir_hook_geo_layout(geo, cps, n, work);
    const int w = geo->pitch16 / 16;
    if (rows == 0 || w < 4) return -1000;

    /* Count non-newline chars in cps: if layout clipped chars off screen, this place is wrong. */
    size_t want_chars = 0;
    for (size_t i = 0; i < n; ++i)
        if (cps[i] != '\n') want_chars++;

    int m = 0, placed = 0, tail_n = 0;
    float tail_sum = 0.0f;
    for (unsigned r = 0; r < rows; ++r) {
        const SafirTextLine *tl = &work->lines[r];
        placed += (int)tl->char_count;
        for (unsigned k = 0; k < tl->char_count && m < MAX_CELLS; ++k) {
            float val = 0.0f;
            if (!cell_edge_density(gray, gw, gh, band, sc, tl->chars[k].screen_box, &val)) continue;
            const int c = ink_class(tl->chars[k].codepoint);
            ink[m] = val;
            cls_arr[m] = (uint8_t)c;
            bw[m] = c >= 2 ? 1.0f : (c == 1 ? 0.5f : 0.0f);
            m++;
        }
        if (tl->char_count == 0) continue;
        const SafirRect last = tl->chars[tl->char_count - 1].screen_box;
        const int32_t row_right =
            geo->wrap_w > 0 ? (int32_t)geo->x0 + geo->wrap_w : (int32_t)geo->x0 + (int32_t)geo->cols * w;
        const int32_t lx1 = (int32_t)last.x + (int32_t)last.w;
        float tv[2];
        int nt = 0;
        for (int e = 1; e <= 2; ++e) {
            const int32_t x = lx1 + (e - 1) * w;
            if (x < 0 || x + w > row_right || x + w > SAFIR_SCREEN_WIDTH) break;
            const SafirRect tb = safir_rect_make((uint16_t)x, last.y, (uint16_t)w, last.h);
            if (cell_edge_density(gray, gw, gh, band, sc, tb, &tv[nt])) nt++;
        }
        if (nt > 0 && m < MAX_CELLS) {
            /* min(tail1, tail2): tolerates both a "next" icon at tail1 and a textbox border at
             * tail2, while still catching real text continuing past the end (high at both). */
            const float mv = (nt == 2 && tv[1] < tv[0]) ? tv[1] : tv[0];
            ink[m] = mv;
            cls_arr[m] = 0;
            bw[m] = 0.0f;
            m++;
            tail_sum += mv;
            tail_n++;
        }
    }
    if (cells_used) *cells_used = m;
    if (rows < SAFIR_MAX_LINES_PER_BOX && (size_t)placed < want_chars) return -950;
    if (m < 6) return -1000;

    float text_sum = 0.0f, blank_sum = 0.0f;
    int text_n = 0, blank_n = 0, strong_n = 0, low_n = 0, solid_n = 0;
    for (int i = 0; i < m; ++i) {
        if (cls_arr[i] >= 1) { text_sum += ink[i]; text_n++; }
        else { blank_sum += ink[i]; blank_n++; }
    }
    if (text_n == 0) return -1000;
    const float text_mean = text_sum / (float)text_n;
    if (text_mean < 0.06f) return -950; /* blank box or soft background */
    for (int i = 0; i < m; ++i) {
        if (cls_arr[i] >= 2) {
            strong_n++;
            if (ink[i] < 0.25f * text_mean) low_n++;
            if (ink[i] >= 0.30f * text_mean) solid_n++;
        }
    }
    if (strong_n > 0 && low_n * 8 > strong_n) return -900 - (low_n > 99 ? 99 : low_n);
    if (tail_n > 0 && tail_sum / (float)tail_n > 0.75f * text_mean) return -800;

    float mi = 0.0f, mw = 0.0f;
    for (int i = 0; i < m; ++i) { mi += ink[i]; mw += bw[i]; }
    mi /= (float)m;
    mw /= (float)m;
    float sxy = 0.0f, sxx = 0.0f, syy = 0.0f;
    for (int i = 0; i < m; ++i) {
        const float a = ink[i] - mi, b = bw[i] - mw;
        sxy += a * b;
        sxx += a * a;
        syy += b * b;
    }
    float corr = (sxx > 1e-6f && syy > 1e-6f) ? sxy / sqrtf(sxx * syy) : 0.0f;
    if (corr < 0.0f) corr = 0.0f;
    const float cov = strong_n > 0 ? (float)solid_n / (float)strong_n : 1.0f;
    if (blank_n > 0) {
        float contrast = 1.0f - (blank_sum / (float)blank_n) / text_mean;
        if (contrast < 0.0f) contrast = 0.0f;
        if (contrast > 1.0f) contrast = 1.0f;
        return (int)(1000.0f * (0.45f * contrast + 0.35f * cov + 0.20f * corr));
    }
    return (int)(1000.0f * (0.65f * cov + 0.35f * corr));
}

int safir_hook_geo_score(const SafirHookGeo *geo, const uint32_t *cps, size_t n, const uint8_t *gray, SafirRect band,
                         SafirOcrResult *work, int *cells_used) {
    if (cells_used) *cells_used = 0;
    if (!geo || !cps || n == 0 || !gray || !work || band.w == 0 || band.h == 0 || geo->pitch16 <= 0 || geo->cols <= 0)
        return -1000;
    const int sc = safir_hook_geo_scale(geo);
    return score_at_pitch(geo, cps, n, gray, band, sc, work, cells_used);
}

static int refine_tail_pad(uint32_t c) {
    static const uint32_t cl[] = { 0x300D, 0x300F, 0xFF09, 0x3011, 0x3009, 0x300B, 0xFF3D, 0xFF5D, 0x0029, 0x005D };
    static const uint32_t cp[] = { 0x3001, 0x3002, 0xFF0C, 0xFF0E, 0x002E, 0x002C };
    if (in_set(c, cl, sizeof(cl) / sizeof(cl[0]))) return 10;
    if (in_set(c, cp, sizeof(cp) / sizeof(cp[0]))) return 12;
    return 4;
}

int safir_hook_geo_refine_ex(const SafirHookGeo *geo, const uint8_t *gray, SafirRect band, int sc, SafirOcrResult *res,
                             int *max_dx_out) {
    static uint16_t ce[SAFIR_SCREEN_WIDTH];
    enum { kRefEdge = 48 };
    if (max_dx_out) *max_dx_out = 0;
    if (!geo || geo->wrap_w <= 0 || !gray || !res || band.w == 0 || band.h == 0 || sc <= 0) return 0;
    const int gw = ((int)band.w + sc - 1) / sc, gh = ((int)band.h + sc - 1) / sc;
    const int pitch = geo->pitch16 / 16;
    if (gw <= 4 || gh < 3 || gw > SAFIR_SCREEN_WIDTH || pitch < 8) return 0;

    int refined = 0, max_dx = 0;
    for (unsigned r = 0; r < res->line_count && r < SAFIR_MAX_LINES_PER_BOX; ++r) {
        SafirTextLine *tl = &res->lines[r];
        const unsigned nc = tl->char_count;
        if (nc < 2 || nc > SAFIR_MAX_CHARS_PER_LINE) continue;

        const int32_t pred_x0 = (int32_t)tl->chars[0].screen_box.x;
        const int32_t pred_x1 = (int32_t)tl->chars[nc - 1].screen_box.x + (int32_t)tl->chars[nc - 1].screen_box.w;
        const int32_t pred_w = pred_x1 - pred_x0;
        if (pred_w <= 4) continue;

        const int pad = pitch / 2 + 2;
        int32_t sx0 = (pred_x0 - pad) & ~1;
        int32_t sx1 = (pred_x1 + pad + 1) & ~1;
        if (sx0 < (int32_t)band.x) sx0 = (int32_t)band.x;
        if (sx1 > (int32_t)band.x + (int32_t)band.w) sx1 = (int32_t)band.x + (int32_t)band.w;

        const int cx0 = (int)((sx0 - (int32_t)band.x) / sc);
        const int cx1 = (int)((sx1 - (int32_t)band.x + sc - 1) / sc);
        const int sw = (cx1 <= gw ? cx1 : gw) - (cx0 >= 0 ? cx0 : 0);
        const int sx0_c = cx0 >= 0 ? cx0 : 0;

        const int32_t by = (int32_t)tl->chars[0].screen_box.y;
        const int32_t bh = (int32_t)tl->chars[0].screen_box.h;
        int cy0 = (int)((by + bh / 8 - (int32_t)band.y) / sc);
        int cy1 = (int)((by + bh - bh / 8 - (int32_t)band.y) / sc);
        if (cy0 < 0) cy0 = 0;
        if (cy1 > gh) cy1 = gh;
        if (sw < 4 || cy1 - cy0 < 3) continue;

        uint16_t max_e = 0;
        for (int x = 0; x < sw; ++x) ce[x] = 0;
        for (int y = cy0; y < cy1; ++y) {
            const uint8_t *row = gray + (size_t)y * gw + sx0_c;
            for (int x = 0; x < sw; ++x) {
                if (x + 1 < sw && abs((int)row[x + 1] - (int)row[x]) > kRefEdge) ce[x]++;
                if (y + 1 < cy1 && abs((int)row[x + gw] - (int)row[x]) > kRefEdge) ce[x]++;
            }
        }
        for (int x = 0; x < sw; ++x)
            if (ce[x] > max_e) max_e = ce[x];
        if (max_e < 4) continue;

        const uint16_t thresh = (uint16_t)(max_e / 8 > 2 ? max_e / 8 : 2);
        const uint16_t min_pk = (uint16_t)(thresh + 1 > 4 ? thresh + 1 : 4);
        int px0_c = (int)((pred_x0 - (int32_t)band.x) / sc) - sx0_c;
        int px1_c = (int)((pred_x1 - (int32_t)band.x) / sc) - sx0_c;
        if (px0_c < 0) px0_c = 0;
        if (px1_c > sw) px1_c = sw;
        int32_t active_px = 0;
        for (int x = px0_c; x < px1_c; ++x)
            if (ce[x] >= thresh) active_px++;
        if (active_px * sc * 6 < pred_w) continue;

        /* Find leftmost and rightmost glyph ink runs, ignoring 1-col border spikes and trailing next icons. */
        int32_t ink_x0 = -1, ink_x1 = -1, prev_b = -1;
        const int32_t gap_break = pitch * 2 / 3 > 18 ? pitch * 2 / 3 : 18;
        int i = 0;
        while (i < sw) {
            while (i < sw && ce[i] < thresh) i++;
            if (i >= sw) break;
            int j = i;
            uint16_t pk = 0;
            while (j < sw) {
                if (ce[j] >= thresh) {
                    if (ce[j] > pk) pk = ce[j];
                    j++;
                } else if (j + 1 < sw && ce[j + 1] >= thresh) {
                    j++;
                } else {
                    break;
                }
            }
            const int32_t ra = (int32_t)band.x + (sx0_c + i) * sc;
            const int32_t rb = (int32_t)band.x + (sx0_c + j) * sc;
            if (ink_x0 < 0) {
                if (rb >= pred_x0 - pad && ra <= pred_x0 + pad && (pk >= min_pk || rb - ra >= 4)) {
                    ink_x0 = ra;
                    ink_x1 = rb;
                    prev_b = rb;
                }
            } else {
                if (rb - ra <= sc && pk < min_pk) {
                    i = j + 1;
                    continue;
                }
                if (ink_x1 - ink_x0 <= sc * 2 && ra - prev_b >= gap_break && ra <= pred_x0 + pad &&
                    (pk >= min_pk || rb - ra >= 4)) {
                    ink_x0 = ra;
                    ink_x1 = rb;
                    prev_b = rb;
                    i = j + 1;
                    continue;
                }
                if (prev_b >= pred_x1 - pitch && ra - prev_b >= gap_break) break;
                if (rb <= pred_x1 + pad) {
                    ink_x1 = rb;
                    prev_b = rb;
                }
            }
            i = j + 1;
        }
        if (ink_x0 < 0 || ink_x1 <= ink_x0) continue;

        int32_t eff_x1 = ink_x1 + refine_tail_pad(tl->chars[nc - 1].codepoint);
        if (eff_x1 > SAFIR_SCREEN_WIDTH) eff_x1 = SAFIR_SCREEN_WIDTH;
        const int32_t ink_w = eff_x1 - ink_x0;
        if (ink_w * 100 < pred_w * 85 || ink_w * 100 > pred_w * 115) continue;

        int32_t edges[SAFIR_MAX_CHARS_PER_LINE + 1];
        edges[0] = ink_x0;
        for (unsigned k = 0; k < nc; ++k) {
            const int32_t ox1 = (int32_t)tl->chars[k].screen_box.x + (int32_t)tl->chars[k].screen_box.w;
            edges[k + 1] = ink_x0 + (int32_t)((int64_t)(ox1 - pred_x0) * ink_w / pred_w);
        }
        const int reach = (pitch / 3) / sc > 2 ? (pitch / 3) / sc : 2;
        for (unsigned k = 1; k < nc; ++k) {
            const int c_approx = (int)((edges[k] - (int32_t)band.x) / sc) - sx0_c;
            int lo = (int)((edges[k - 1] - (int32_t)band.x) / sc) - sx0_c + 1;
            int hi = (int)((edges[k + 1] - (int32_t)band.x) / sc) - sx0_c - 1;
            if (lo < c_approx - reach) lo = c_approx - reach;
            if (hi > c_approx + reach) hi = c_approx + reach;
            if (lo < 0) lo = 0;
            if (hi >= sw) hi = sw - 1;
            int best_c = c_approx;
            int32_t best_v = 0x7FFFFFFF;
            for (int cc = lo; cc <= hi; ++cc) {
                const int32_t d = abs(cc - c_approx);
                const int32_t v = (int32_t)ce[cc] * 16 + d;
                if (v < best_v) {
                    best_v = v;
                    best_c = cc;
                }
            }
            if (lo <= hi) edges[k] = (int32_t)band.x + (sx0_c + best_c) * sc;
        }
        edges[nc] = ink_x1 + 2;
        if (edges[nc] <= edges[nc - 1] + 2) edges[nc] = edges[nc - 1] + 2;
        if (edges[nc] > SAFIR_SCREEN_WIDTH) edges[nc] = SAFIR_SCREEN_WIDTH;

        for (unsigned k = 0; k < nc; ++k) {
            int32_t x = edges[k] < 0 ? 0 : edges[k];
            int32_t w = edges[k + 1] - x;
            if (w < 2) w = 2;
            if (x + w > SAFIR_SCREEN_WIDTH) w = SAFIR_SCREEN_WIDTH - x;
            if (ink_class(tl->chars[k].codepoint) >= 2) {
                const int32_t old_c2 = (int32_t)tl->chars[k].screen_box.x * 2 + (int32_t)tl->chars[k].screen_box.w;
                const int32_t new_c2 = x * 2 + w;
                const int dc = abs((int)(new_c2 - old_c2)) / 2;
                if (dc > max_dx) max_dx = dc;
            }
            tl->chars[k].screen_box.x = (uint16_t)x;
            tl->chars[k].screen_box.w = (uint16_t)(w > 0 ? w : 1);
        }
        refined++;
    }
    if (max_dx_out) *max_dx_out = max_dx;
    return refined;
}

int safir_hook_geo_refine(const SafirHookGeo *geo, const uint8_t *gray, SafirRect band, int sc, SafirOcrResult *res) {
    return safir_hook_geo_refine_ex(geo, gray, band, sc, res, NULL);
}

int safir_hook_geo_format(uint64_t title, const SafirHookGeo *geo, char *out, size_t cap) {
    if (!geo || !out || cap == 0) return 0;
    const int wrap_w = geo->wrap_w > 0 ? geo->wrap_w : 0;
    const int n = snprintf(out, cap, "%016llX %d %d %d %d %d %d %d", (unsigned long long)title, geo->x0, geo->y0,
                           geo->pitch16, geo->line_h, geo->char_h, geo->cols, wrap_w);
    return n > 0 && (size_t)n < cap;
}

int safir_hook_geo_parse_ex(const char *line, uint64_t title, SafirHookGeo *geo, int *is_legacy) {
    unsigned long long t = 0;
    int v[7] = { 0 };
    if (is_legacy) *is_legacy = 0;
    if (!line || !geo) return 0;
    const int n = sscanf(line, "%16llx %d %d %d %d %d %d %d", &t, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]);
    if ((n != 7 && n != 8) || t != title || v[2] <= 0 || v[3] <= 0 || v[4] <= 0 || v[5] <= 0) return 0;
    if (n == 8 && (v[6] < 0 || v[6] > SAFIR_SCREEN_WIDTH)) return 0;
    memset(geo, 0, sizeof(*geo));
    geo->x0 = (int16_t)v[0];
    geo->y0 = (int16_t)v[1];
    geo->pitch16 = (int16_t)v[2];
    geo->line_h = (int16_t)v[3];
    geo->char_h = (int16_t)v[4];
    geo->cols = (int16_t)v[5];
    geo->wrap_w = (n == 8) ? (int16_t)v[6] : 0;
    if (is_legacy) *is_legacy = (n == 7) ? 1 : 0;
    return 1;
}

int safir_hook_geo_parse(const char *line, uint64_t title, SafirHookGeo *geo) {
    return safir_hook_geo_parse_ex(line, title, geo, NULL);
}

static int is_open_bracket_cp(uint32_t cp) {
    return cp == '(' || cp == '[' || cp == '{' ||
           cp == 0x3008 /* 〈 */ || cp == 0x300A /* 《 */ ||
           cp == 0x300C /* 「 */ || cp == 0x300E /* 『 */ ||
           cp == 0x3010 /* 【 */ || cp == 0x3014 /* 〔 */ ||
           cp == 0x301D /* 〝 */ || cp == 0xFF08 /* （ */ ||
           cp == 0xFF3B /* ［ */ || cp == 0xFF5B /* ｛ */;
}

int safir_hook_geo_is_provisional(const SafirHookGeo *geo, const uint32_t *cps, size_t n) {
    if (!geo || geo->wrap_w > 0 || !cps || n == 0) return 0;
    int nrows = 0;
    int nchars = 0;
    int in_row = 0;
    uint32_t first_cp = 0;
    for (size_t i = 0; i < n; i++) {
        const uint32_t cp = cps[i];
        if (cp == '\r') continue;
        if (cp == '\n') {
            in_row = 0;
            continue;
        }
        if (cp == ' ' || cp == '\t' || cp == 0x3000) continue;
        if (!in_row) {
            in_row = 1;
            nrows++;
        }
        if (first_cp == 0) first_cp = cp;
        nchars++;
    }
    if (nrows > 1) return 0;
    return nchars < 10 || (nchars < 14 && is_open_bracket_cp(first_cp));
}
