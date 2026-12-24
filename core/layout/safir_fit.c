/*
 * core/layout/safir_fit.c
 *
 * See include/safir_fit.h. A shortest path over the boundaries between glyphs: a boundary
 * should cross no ink, a character should be about as wide as its kind usually is, and no ink
 * should be left over. Two ideas of "usual" are tried, a fixed cell (most visual novels) and a
 * proportional font, and the cheaper one is kept.
 */
#include "safir_fit.h"

#include "safir_ledger.h"
#include "safir_types.h"

#include <limits.h>
#include <string.h>

#define FIT_MAX_N SAFIR_MAX_CHARS_PER_LINE
#define FIT_WIN 112                  /* right-edge positions per character */
#define FIT_BIG (INT32_MAX / 4)
_Static_assert(FIT_WIN * 14 / 17 + 2 <= UINT8_MAX, "a character's width fits from_w");

enum { K_SPACE, K_OPEN, K_CLOSE, K_MID, K_HALF, K_SMALL, K_KANA, K_THIN, K_FULL }; /* K_THIN: a kanji with little ink */

static bool one_of(uint32_t c, const uint16_t *set, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        if (set[i] == c) return true;
    return false;
}

static uint8_t kind_of(uint32_t c) {
    static const uint16_t open[] = { 0x300C, 0x300E, 0xFF08, 0x3010, 0x3008, 0x300A, 0xFF3B, 0xFF5B, 0x3014 };
    static const uint16_t close[] = { 0x300D, 0x300F, 0xFF09, 0x3011, 0x3009, 0x300B, 0xFF3D, 0xFF5D, 0x3015,
                                      0x3001, 0x3002, 0xFF0C, 0xFF0E };
    static const uint16_t mid[] = { 0x30FB, 0x2026, 0x2025, 0xFF01, 0xFF1F, 0xFF1A, 0xFF1B, 0x2015, 0x2014, 0x2500 };
    static const uint16_t small[] = { 0x3041, 0x3043, 0x3045, 0x3047, 0x3049, 0x3063, 0x3083, 0x3085, 0x3087, 0x308E,
                                      0x30A1, 0x30A3, 0x30A5, 0x30A7, 0x30A9, 0x30C3, 0x30E3, 0x30E5, 0x30E7, 0x30EE };
    if (c == 0x3000 || c == 0x20) return K_SPACE;
    if (one_of(c, open, sizeof(open) / sizeof(open[0]))) return K_OPEN;
    if (one_of(c, close, sizeof(close) / sizeof(close[0]))) return K_CLOSE;
    if (one_of(c, mid, sizeof(mid) / sizeof(mid[0]))) return K_MID;
    if (c < 0x1100 || (c >= 0xFF61 && c <= 0xFFDC)) return K_HALF;
    if (one_of(c, small, sizeof(small) / sizeof(small[0]))) return K_SMALL;
    if (c >= 0x3041 && c <= 0x30FF) return K_KANA;
    static const uint16_t thin[] = { 0x4E00, 0x4E8C, 0x4E09, 0x5341, 0x4EBA, 0x5165, 0x516B, 0x4E01, 0x53E3, 0x5DE5 };
    if (one_of(c, thin, sizeof(thin) / sizeof(thin[0]))) return K_THIN;
    return K_FULL;
}

/* Cost of a character `w` columns wide, 100 = a clear mismatch. p16: the pitch. slack: free, in
 * 1/1000 of a full cell. */
static int32_t width_cost(uint8_t kind, int w, int32_t p16, bool fixed, int slack, bool hooked) {
    const int r = (int)((int64_t)w * 16 * 1000 / p16); /* 1000 = a full cell */
    int want = 1000, tol = 45, alt = 0, extra = 0;
    if (fixed) {
        if (kind == K_OPEN || kind == K_CLOSE || kind == K_MID) alt = 500;
        else if (kind == K_HALF) { want = 500; alt = 1000; }
    } else {
        switch (kind) {
        case K_FULL: case K_THIN: tol = 90; break;
        case K_KANA: want = 880; tol = 130; break;
        case K_SMALL: want = 740; tol = 160; break;
        case K_HALF: want = 540; tol = 200; break;
        default: want = 650; tol = 350; break;
        }
    }
    int d = r > want ? r - want : want - r;
    if (alt) {
        const int d2 = r > alt ? r - alt : alt - r;
        if (d2 < d) { d = d2; extra = hooked && kind == K_MID ? 30 : 0; }
    }
    d = d > slack ? d - slack : 0;
    const int32_t q = (int32_t)d * 10 / tol; /* 10 = one tolerance */
    return extra + (q < 30 ? q * q / 5 : 180 + (q - 30) * 12);
}

typedef struct {
    int w, h;
    uint16_t ink[SAFIR_FIT_MAX_W];     /* ink of a column, 16 = one full row's worth */
    uint32_t sum[SAFIR_FIT_MAX_W + 1]; /* its running total */
    uint8_t cut[SAFIR_FIT_MAX_W + 1];  /* cost of a boundary left of column p */
    int32_t best[FIT_WIN], next[FIT_WIN];
    uint8_t from_w[FIT_MAX_N][FIT_WIN]; /* width of the character that ends here */
    uint8_t from_k[FIT_MAX_N][FIT_WIN]; /* the previous character's right edge, in its window */
    int16_t lo[FIT_MAX_N];
    int cells; /* how much of best[] is used */
    int near;  /* a left-over glyph lies this close behind the last character; 0 = any distance */
    int16_t l[FIT_MAX_N], r[FIT_MAX_N], bl[FIT_MAX_N], br[FIT_MAX_N];
    uint32_t hist[256];
    int slack; /* what a width may be off for free: 0, or half a column when readings are compared */
} Fit; /* 40 KB of POOL_OCR_SCRATCH for one call (under the engine lock, like every scan) */

/* Ink per column: how far each pixel is from the background towards the text colour. */
/* known: the range measured on another row of the text, 0 = estimate it here. Returns the range between
 * background and text, 0 when there is no text. */
static int ink_profile(Fit *f, const uint8_t *gray, size_t stride, bool dark, int known) {
    uint32_t *const hist = f->hist;
    memset(hist, 0, sizeof(f->hist));
    for (int y = 0; y < f->h; ++y)
        for (int x = 0; x < f->w; ++x) hist[gray[(size_t)y * stride + x]]++;
    int bg = 0;
    uint32_t top = 0, run = 0;
    for (int v = 0; v < 256; ++v) { /* the busiest 9 neighbouring levels */
        run += hist[v];
        if (v >= 9) run -= hist[v - 9];
        if (run > top) { top = run; bg = v >= 4 ? v - 4 : 0; }
    }
    /* The text colour: the 3% of pixels furthest from the background on the text's side. */
    uint32_t left = (uint32_t)(f->w * f->h) * 3u / 100u + 1u;
    int text = dark ? 0 : 255;
    for (int k = 0; k < 256; ++k) {
        const int v = dark ? k : 255 - k;
        text = v;
        if (hist[v] >= left) break;
        left -= hist[v];
    }
    const int seen = dark ? bg - text : text - bg, room = dark ? bg : 255 - bg, range = known ? known < room ? known : room : seen;
    if (range < 24) return 0;
    const int lo = range * 3 / 10, hi = range * 7 / 10;
    for (int x = 0; x < f->w; ++x) f->ink[x] = 0;
    for (int y = 0; y < f->h; ++y) {
        const uint8_t *row = gray + (size_t)y * stride;
        for (int x = 0; x < f->w; ++x) {
            const int v = dark ? bg - row[x] : row[x] - bg;
            if (v > lo) f->ink[x] = (uint16_t)(f->ink[x] + (v >= hi ? 16 : 16 * (v - lo) / (hi - lo)));
        }
    }
    return range;
}

static void prepare_costs(Fit *f) {
    f->sum[0] = 0;
    for (int x = 0; x < f->w; ++x) f->sum[x + 1] = f->sum[x] + f->ink[x];
    /* One stroke crossed is about h/14 rows; 60 per stroke, at most 230. */
    for (int p = 0; p <= f->w; ++p) {
        const uint32_t a = p > 0 ? f->ink[p - 1] : 0, b = p < f->w ? f->ink[p] : 0;
        const uint32_t m = a < b ? a : b;
        const uint32_t c = (m * 60u * 14u) / (16u * (uint32_t)f->h) + (a + b > 0 ? 3u : 0u);
        f->cut[p] = (uint8_t)(c > 230 ? 230 : c);
    }
}

/* Does each cell hold the kind of glyph it should? A bracket or a full stop has little ink, a kanji
 * has much. One character too many or too few in a row shows here from that place on. */
static int32_t kind_cost(const Fit *f, const uint8_t *kind, unsigned n) {
    uint32_t sum = 0, m = 0;
    for (unsigned i = 0; i < n; ++i)
        if (kind[i] >= K_KANA) { sum += f->sum[f->r[i]] - f->sum[f->l[i]]; m++; }
    if (m < 2 || sum == 0) return 0;
    int32_t c = 0;
    for (unsigned i = 0; i < n; ++i) {
        const int32_t q = (int32_t)((uint64_t)(f->sum[f->r[i]] - f->sum[f->l[i]]) * m * 100 / sum); /* 100 = average */
        const int32_t off = kind[i] < K_HALF ? q - 60 : kind[i] == K_FULL ? 50 - q : kind[i] == K_KANA ? 25 - q : 0;
        if (off > 0) c += off < 40 ? off * 3 : 120;
    }
    return c;
}

/* Characters 0..n-1 were placed and best[] belongs to the last one: the cost of a row that ends here,
 * with the ink that is left over, and the cells in l/r. */
static int32_t finish(Fit *f, unsigned n) {
    const int w = f->w, prev_lo = f->lo[n - 1], prev_n = f->cells;
    int32_t total = FIT_BIG;
    int at = -1;
    for (int k = 0; k < prev_n; ++k) {
        if (f->best[k] >= FIT_BIG) continue;
        const int e = prev_lo + k, near = f->near && e + f->near < w ? e + f->near : w;
        int32_t rest = (int32_t)((f->sum[near] - f->sum[e]) * 40u / (uint32_t)(f->h * 16));
        int32_t far = (int32_t)((f->sum[w] - f->sum[near]) * 40u / (uint32_t)(f->h * 16));
        if (rest > 300) rest = 300;
        rest += far > 100 ? 100 : far; /* scenery beside the textbox */
        if (f->best[k] + rest < total) { total = f->best[k] + rest; at = prev_lo + k; }
    }
    if (at < 0) return FIT_BIG;
    for (unsigned i = n; i-- > 0;) {
        const int k = at - f->lo[i];
        f->r[i] = (int16_t)at;
        f->l[i] = (int16_t)(at - f->from_w[i][k]);
        if (i > 0) at = f->lo[i - 1] + f->from_k[i][k];
    }
    return total;
}

/* One shortest path with pitch p16. The cost, FIT_BIG when there is none; l/r on success. */
/* pull: what a character a whole pitch away from its expected place costs. FOLLOW: only the first
 * character is expected somewhere, each other one comes after the one before it. */
enum { FOLLOW = -1 };
/* ends: also what a row costs that ends after n_min, n_min + 1 ... n characters (kind_cost included). */
static int32_t solve(Fit *f, const uint8_t *kind, const int32_t *centre, unsigned n, int32_t p16, bool fixed, int pull,
                     unsigned n_min, int32_t *ends) {
    const int w = f->w, pitch = (p16 + 8) / 16;
    const int wmin = pitch * 3 / 10 > 1 ? pitch * 3 / 10 : 1, wmax = pitch * 14 / 10 + 1;
    const int speck = f->h / 12 > 1 ? f->h / 12 * 16 : 16; /* ink that is not a glyph */
    int prev_lo = 0, prev_n = 0;
    f->near = pull == FOLLOW ? pitch * 5 / 4 : 0;
    for (unsigned i = 0; i < n; ++i) {
        int lo, hi, weight = pull;
        int32_t mid = 0;
        if (pull == FOLLOW && i > 0) {
            int e = 0;
            for (int k = 1; k < prev_n; ++k)
                if (f->best[k] < f->best[e]) e = k;
            lo = prev_lo + e + pitch / 10;
            hi = prev_lo + e + pitch * 17 / 10;
            weight = 0;
        } else {
            mid = centre[i];
            lo = mid / 16 + pitch / 2 - pitch;
            hi = mid / 16 + pitch / 2 + pitch * 7 / 10;
            if (pull == FOLLOW) weight = 600;
        }
        if (lo < 1) lo = 1;
        if (hi > w) hi = w;
        if (hi - lo + 1 > FIT_WIN) lo = hi - FIT_WIN + 1;
        if (hi < lo) return FIT_BIG; /* the rectangle is full */
        f->lo[i] = (int16_t)lo;
        const int cells = hi - lo + 1;
        for (int k = 0; k < cells; ++k) f->next[k] = FIT_BIG;

        /* Left edges from the earliest useful one: either the previous right edge, or later
         * after a gap. Ink inside a gap costs as much as it weighs. */
        int start = lo - wmax;
        if (i == 0) { if (start < 0) start = 0; }
        else if (start < prev_lo) start = prev_lo;
        int32_t carry = FIT_BIG;
        int carry_from = start;
        if (i == 0) carry = (int32_t)(f->sum[start] * 40u / (uint32_t)(f->h * 16)), carry = carry > 300 ? 300 : carry;
        else
            for (int p = prev_lo; p < start && p < prev_lo + prev_n; ++p) {
                const int32_t v = f->best[p - prev_lo] + 60 +
                                  (int32_t)((f->sum[start] - f->sum[p]) * 40u / (uint32_t)(f->h * 16));
                if (v < carry) { carry = v; carry_from = p; }
            }
        for (int p = start; p < hi; ++p) {
            int32_t at = carry;
            int from = carry_from;
            if (i > 0 && p >= prev_lo && p < prev_lo + prev_n && f->best[p - prev_lo] <= at) {
                at = f->best[p - prev_lo];
                from = p;
            }
            if (at < FIT_BIG) {
                const int32_t base = at + f->cut[p] / 2;
                int r0 = p + wmin, r1 = p + wmax;
                if (r0 < lo) r0 = lo;
                if (r1 > hi) r1 = hi;
                for (int r = r0; r <= r1; ++r) {
                    int32_t v = base + f->cut[r] / 2 + width_cost(kind[i], r - p, p16, fixed, f->slack, pull == FOLLOW);
                    if (v >= f->next[r - lo]) continue;
                    if (f->sum[r] - f->sum[p] < (uint32_t)speck) v += kind[i] >= K_HALF ? 700 : kind[i] == K_SPACE ? 0 : 250;
                    else if (kind[i] == K_SPACE) v += 250; /* ink in a space, or no glyph where one should be */
                    /* the pull to where the character was seen */
                    const int d = (p + r) * 8 - mid;
                    if (weight) v += (int32_t)((int64_t)d * d * weight / ((int64_t)p16 * p16));
                    if (v < f->next[r - lo]) {
                        f->next[r - lo] = v;
                        f->from_w[i][r - lo] = (uint8_t)(r - p);
                        f->from_k[i][r - lo] = (uint8_t)(from - prev_lo);
                    }
                }
            }
            /* the gap grows by one column */
            const int32_t skip = (int32_t)(f->ink[p] * 40u / (uint32_t)(f->h * 16));
            if (i > 0 && p >= prev_lo && p < prev_lo + prev_n && f->best[p - prev_lo] + 60 < carry) {
                carry = f->best[p - prev_lo] + 60;
                carry_from = p;
            }
            if (carry < FIT_BIG) carry += skip;
            if (i == 0 && carry > 300) carry = 300;
        }
        memcpy(f->best, f->next, sizeof(f->best));
        prev_lo = lo;
        prev_n = cells;
        f->cells = cells;
        if (ends && i + 1 >= n_min) {
            ends[i + 1 - n_min] = finish(f, i + 1);
            if (ends[i + 1 - n_min] < FIT_BIG) ends[i + 1 - n_min] += kind_cost(f, kind, i + 1);
        }
    }
    return finish(f, n);
}

/* The advance of a full cell from the centres: the median step between neighbours. */
static int32_t pitch_from_centres(const uint8_t *kind, const int32_t *centre, unsigned n) {
    int32_t d[FIT_MAX_N];
    unsigned m = 0;
    for (unsigned i = 0; i + 1 < n; ++i)
        if (kind[i] >= K_KANA && kind[i + 1] >= K_KANA) d[m++] = centre[i + 1] - centre[i];
    if (m < 3)
        for (m = 0; m + 1 < n; ++m) d[m] = centre[m + 1] - centre[m];
    if (m == 0) return 0;
    for (unsigned a = 1; a < m; ++a)
        for (unsigned b = a; b > 0 && d[b - 1] > d[b]; --b) { const int32_t t = d[b]; d[b] = d[b - 1]; d[b - 1] = t; }
    /* the steps are quantised: the mean of the middle half is finer than the median */
    int64_t s = 0;
    unsigned k = 0;
    for (unsigned a = m / 4; a < m - m / 4; ++a, ++k) s += d[a];
    return (int32_t)(s / (int64_t)k);
}

/* The advance is known to a few percent; the ink says which of these it is. */
static const int kTry[] = { 1000, 965, 1035, 930, 1070 };

static bool fit_line(Fit *f, const uint8_t *gray, size_t stride, unsigned w, unsigned h, int dark, const uint32_t *cps,
                     const int32_t *centre, unsigned n, int32_t pitch16, const SafirFitFont *font, SafirFitSpan *out) {
    f->w = (int)w;
    f->h = (int)h;
    f->slack = 0;
    uint8_t kind[FIT_MAX_N];
    for (unsigned i = 0; i < n; ++i) kind[i] = kind_of(cps[i]);
    const int32_t p0 = pitch16 > 0 ? pitch16 : n > 1 ? pitch_from_centres(kind, centre, n) : (int32_t)h * 16;
    if (p0 < 16 * 6 || p0 > (int32_t)h * 16 * 2 || p0 * 17 / 10 / 16 + 1 > FIT_WIN) return false;

    const bool known = font && font->range > 0;
    if (known) dark = font->dark;
    int32_t best = FIT_BIG;
    int used = -1;
    for (int d = 0; d <= 1; ++d) {
        if (dark >= 0 && d != (dark != 0)) continue;
        if (!ink_profile(f, gray, stride, d != 0, known ? font->range : 0)) continue;
        prepare_costs(f);
        for (int fixed = 1; fixed >= 0; --fixed)
            for (unsigned k = 0; k < (known ? 1u : 5u); ++k) {
                if (known && fixed != font->fixed) continue;
                const int32_t c = solve(f, kind, centre, n, known ? font->pitch16 : p0 * kTry[k] / 1000, fixed != 0,
                                        pitch16 > 0 ? FOLLOW : 40, 0, NULL);
                if (c < best) {
                    best = c;
                    used = d;
                    memcpy(f->bl, f->l, sizeof(f->bl));
                    memcpy(f->br, f->r, sizeof(f->br));
                }
            }
    }
    if (used < 0) return false;
    if (dark < 0 && used == 0) (void)ink_profile(f, gray, stride, false, 0); /* the second try overwrote it */

    /* From cells to glyphs: each side goes to the ink, plus a margin that stays on this side
     * of the middle of the gap to the next glyph. */
    const int margin = (int)h / 12 > 1 ? (int)h / 12 : 1;
    int a[FIT_MAX_N], b[FIT_MAX_N];
    for (unsigned i = 0; i < n; ++i) {
        a[i] = f->bl[i];
        b[i] = f->br[i];
        while (a[i] < b[i] && f->ink[a[i]] < 8) ++a[i];
        while (b[i] > a[i] && f->ink[b[i] - 1] < 8) --b[i];
        if (b[i] <= a[i]) { a[i] = f->bl[i]; b[i] = f->br[i]; } /* a space, or a glyph not seen */
    }
    for (unsigned i = 0; i < n; ++i) {
        int l = a[i] - margin, r = b[i] + margin;
        if (i > 0 && l < (b[i - 1] + a[i]) / 2) l = (b[i - 1] + a[i]) / 2;
        if (i + 1 < n && r > (b[i] + a[i + 1]) / 2) r = (b[i] + a[i + 1]) / 2;
        if (l < 0) l = 0;
        if (r > (int)w) r = (int)w;
        if (r <= l) r = l + 1;
        out[i] = (SafirFitSpan){ f->bl[i], f->br[i], (int16_t)l, (int16_t)r };
    }
    return true;
}

bool safir_fit_ends(const uint8_t *gray, size_t stride, unsigned w, unsigned h, SafirFitFont *font, const uint32_t *cps,
                    int32_t centre0, unsigned n_min, unsigned n_max, int32_t pitch16, int32_t *cost) {
    if (!gray || n_min == 0 || n_max < n_min || n_max > FIT_MAX_N || w < 8 || w > SAFIR_FIT_MAX_W || h < 6 ||
        pitch16 < 16 * 6 || pitch16 > (int32_t)h * 16 * 2 || pitch16 * 17 / 10 / 16 + 1 > FIT_WIN) return false;
    const size_t mark = safir_pool_used(POOL_OCR_SCRATCH);
    Fit *f = (Fit *)safir_alloc(POOL_OCR_SCRATCH, sizeof(Fit));
    const unsigned m = n_max - n_min + 1;
    int32_t low = FIT_BIG;
    for (unsigned k = 0; k < m; ++k) cost[k] = FIT_BIG;
    if (f) {
        f->w = (int)w;
        f->h = (int)h;
        f->slack = 16 * 600 / (int)pitch16;
        uint8_t kind[FIT_MAX_N];
        int32_t ends[FIT_MAX_N];
        for (unsigned i = 0; i < n_max; ++i) kind[i] = kind_of(cps[i]);
        const SafirFitFont known = *font;
        for (int d = 0; d <= 1; ++d) {
            if (known.range > 0 && d != known.dark) continue;
            const int range = ink_profile(f, gray, stride, d != 0, known.range);
            if (range == 0) continue;
            prepare_costs(f);
            for (int fixed = 1; fixed >= 0; --fixed) {
                if (known.range > 0 && fixed != known.fixed) continue;
                for (unsigned t = 0; t < (known.range > 0 ? 1u : 5u); ++t) {
                    const int32_t p = known.range > 0 ? known.pitch16 : pitch16 * kTry[t] / 1000;
                    for (unsigned k = 0; k < m; ++k) ends[k] = FIT_BIG;
                    (void)solve(f, kind, &centre0, n_max, p, fixed != 0, FOLLOW, n_min, ends);
                    unsigned at = m;
                    for (unsigned k = 0; k < m; ++k) {
                        if (ends[k] < cost[k]) cost[k] = ends[k];
                        if (ends[k] < low) {
                            low = ends[k];
                            at = k;
                        }
                    }
                    if (at < m && known.range == 0) *font = (SafirFitFont){ (int8_t)d, (int8_t)fixed, (int16_t)range, p };
                }
            }
        }
    }
    safir_pool_rewind(POOL_OCR_SCRATCH, mark);
    for (unsigned k = 0; k < m; ++k)
        if (cost[k] >= FIT_BIG) cost[k] = -1;
    return low < FIT_BIG;
}

bool safir_fit_line(const uint8_t *gray, size_t stride, unsigned w, unsigned h, int dark, const uint32_t *cps,
                    const int32_t *centre, unsigned n, int32_t pitch16, const SafirFitFont *font, SafirFitSpan *out) {
    if (!gray || n == 0 || n > FIT_MAX_N || w < 8 || w > SAFIR_FIT_MAX_W || h < 6) return false;
    const size_t mark = safir_pool_used(POOL_OCR_SCRATCH);
    Fit *f = (Fit *)safir_alloc(POOL_OCR_SCRATCH, sizeof(Fit));
    const bool ok = f && fit_line(f, gray, stride, w, h, dark, cps, centre, n, pitch16, font, out);
    safir_pool_rewind(POOL_OCR_SCRATCH, mark);
    return ok;
}
