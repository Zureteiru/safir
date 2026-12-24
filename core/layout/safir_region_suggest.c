/*
 * core/layout/safir_region_suggest.c
 *
 * Textbox guess from one full-screen scan (see include/safir_region_suggest.h).
 */
#include "safir_region_suggest.h"
#include "safir_hook_find.h" /* safir_find_same */
#include <string.h>

#define SCREEN_W 1280
#define SCREEN_H 720
#define MIN_LINE_H 14   /* smaller is furigana or UI noise */
#define MAX_LINE_H 110  /* larger is a title or logo */
#define MIN_JP_CHARS 4  /* a group with less is not dialogue */
#define MIN_BOX_H 48

typedef struct {
    int x0, y0, x1, y1;
    int jp;
    uint8_t id; /* in the scan's result */
} Line;

static bool is_jp(uint32_t cp) {
    return (cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF);
}

static int imax(int a, int b) { return a > b ? a : b; }
static int imin(int a, int b) { return a < b ? a : b; }

/* Does b (below a) continue a's block? */
static bool joins(const Line *first, const Line *a, const Line *b) {
    const int ha = a->y1 - a->y0, hb = b->y1 - b->y0;
    const int gap = b->y0 - a->y1;
    if (gap > imax(ha, hb)) return false;
    if (ha > 2 * hb || hb > 2 * ha) return false;
    const bool overlap = b->x0 < a->x1 && a->x0 < b->x1;
    const int dx = b->x0 - first->x0;
    return overlap || (dx < 0 ? -dx : dx) <= SCREEN_W / 24;
}

/* The lines of plausible text height, by top edge. */
static int collect(const SafirOcrResult *res, Line *lines) {
    int n = 0;
    for (unsigned l = 0; l < res->line_count && l < SAFIR_MAX_LINES_PER_BOX; ++l) {
        const SafirTextLine *t = &res->lines[l];
        if (t->char_count == 0) continue;
        Line ln = { SCREEN_W, SCREEN_H, 0, 0, 0, (uint8_t)l };
        for (unsigned k = 0; k < t->char_count; ++k) {
            const SafirRect *b = &t->chars[k].screen_box;
            ln.x0 = imin(ln.x0, b->x);
            ln.y0 = imin(ln.y0, b->y);
            ln.x1 = imax(ln.x1, b->x + b->w);
            ln.y1 = imax(ln.y1, b->y + b->h);
            if (is_jp(t->chars[k].codepoint)) ln.jp++;
        }
        const int h = ln.y1 - ln.y0;
        if (h < MIN_LINE_H || h > MAX_LINE_H || ln.x1 <= ln.x0) continue;
        /* insertion by top edge */
        int i = n++;
        while (i > 0 && lines[i - 1].y0 > ln.y0) {
            lines[i] = lines[i - 1];
            --i;
        }
        lines[i] = ln;
    }
    return n;
}

typedef struct {
    int start, end; /* lines[start..end) */
    int x0, x1, y0, y1;
    int med, pitch;
} Group;

/* The block with the most kana and kanji. */
static bool find_group(const Line *lines, int n, Group *g) {
    int best_start = -1, best_end = -1, best_jp = 0;
    for (int s = 0; s < n;) {
        int e = s + 1, jp = lines[s].jp;
        while (e < n && joins(&lines[s], &lines[e - 1], &lines[e])) jp += lines[e++].jp;
        if (jp > best_jp) {
            best_jp = jp;
            best_start = s;
            best_end = e;
        }
        s = e;
    }
    if (best_start < 0 || best_jp < MIN_JP_CHARS) return false;

    /* Median line height and line pitch of the group. */
    int hs[SAFIR_MAX_LINES_PER_BOX], m = 0;
    g->x0 = SCREEN_W;
    g->x1 = 0;
    for (int i = best_start; i < best_end; ++i) {
        int h = lines[i].y1 - lines[i].y0, j = m++;
        while (j > 0 && hs[j - 1] > h) { hs[j] = hs[j - 1]; --j; }
        hs[j] = h;
        g->x0 = imin(g->x0, lines[i].x0);
        g->x1 = imax(g->x1, lines[i].x1);
    }
    g->med = hs[m / 2];
    const int count = best_end - best_start;
    g->pitch = g->med * 3 / 2;
    if (count >= 2) g->pitch = (lines[best_end - 1].y0 - lines[best_start].y0) / (count - 1);
    if (g->pitch < g->med) g->pitch = g->med;
    g->start = best_start;
    g->end = best_end;
    g->y0 = lines[best_start].y0;
    g->y1 = lines[best_end - 1].y1;
    return true;
}

static SafirRect even_rect(int x0, int y0, int x1, int y1) {
    x0 = imax(0, x0) & ~1;
    y0 = imax(0, y0) & ~1;
    x1 = imin(SCREEN_W, x1);
    y1 = imin(SCREEN_H, y1);
    const SafirRect r = { (uint16_t)x0, (uint16_t)y0, (uint16_t)((x1 - x0) & ~1), (uint16_t)((y1 - y0) & ~1) };
    return r;
}

bool safir_region_suggest(const SafirOcrResult *res, SafirRect *out) {
    if (!res || !out) return false;
    Line lines[SAFIR_MAX_LINES_PER_BOX];
    Group g;
    if (!find_group(lines, collect(res, lines), &g)) return false;
    const int count = g.end - g.start;
    int y0 = g.y0 - g.med / 2;
    int y1 = g.y1 + g.med / 2;
    if (count < 3) y1 += (3 - count) * g.pitch; /* room for a longer message than this one */
    /* Later messages run further right than this one (the left edge is where every line
     * starts): keep the left edge, open the right side to near the screen edge. */
    const int x0 = imax(0, g.x0 - g.med);
    const int x1 = imax(g.x1 + g.med, SCREEN_W - imin(x0, 96));
    y0 = imax(0, y0);
    y1 = imin(SCREEN_H, y1);
    if (y1 - y0 < MIN_BOX_H) y0 = imax(0, y1 - MIN_BOX_H);
    *out = even_rect(x0, y0, x1, y1);
    return out->w > 0 && out->h > 0;
}

/* ---- The automatic textbox ---- */

#define AUTO_MIN_TOP 450    /* dialogue starts here or lower: choices, titles and the HOME menu stand higher */
#define AUTO_MAX_LEFT 640   /* ...and in the left half: button hints stand on the right */
#define AUTO_MAX_H 330      /* taller is a page of text */

static bool same_rect(SafirRect a, SafirRect b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }

static int jp_lines_in(const Line *lines, int n, SafirRect box) {
    int k = 0;
    for (int i = 0; i < n; ++i) {
        const int cy = (lines[i].y0 + lines[i].y1) / 2;
        if (lines[i].jp && cy >= box.y && cy < box.y + box.h) ++k;
    }
    return k;
}

void safir_autobox_reset(SafirAutoBox *a, const SafirRect *box) {
    memset(a, 0, sizeof(*a));
    if (!box) return;
    a->box = *box;
    a->have = true;
    a->lines = 3;
}

SafirRect safir_autobox_rect(const SafirAutoBox *a) {
    const SafirRect all = { 0, 0, SCREEN_W, SCREEN_H };
    return a->have && !a->full ? a->box : all;
}

/* The box for what the scans showed: a line of room above and below, and at least three rows. */
static SafirRect box_for(SafirRect t, int low, int med, int pitch) {
    const int x0 = imax(0, t.x - med * 3 / 2);
    const int bottom = imax(t.y + t.h, low + 3 * pitch);
    return even_rect(x0, t.y - med, imax(t.x + t.w + med, SCREEN_W - imin(x0, 96)), bottom + pitch);
}

static SafirRect rect_union(SafirRect a, SafirRect b) {
    return even_rect(imin(a.x, b.x), imin(a.y, b.y), imax(a.x + a.w, b.x + b.w), imax(a.y + a.h, b.y + b.h));
}

/* The block's text plus the name line above it, which stands apart in many games. */
static SafirRect with_name(const Line *lines, const Group *g) {
    int x0 = g->x0, y0 = g->y0;
    for (int i = g->start - 1; i >= 0; --i) {
        const Line *l = &lines[i];
        const int h = l->y1 - l->y0;
        if (g->y0 - l->y1 > 2 * g->med || h > 2 * g->med) break;
        if (l->x1 < g->x0 - 6 * g->med || l->x0 > (g->x0 + SCREEN_W) / 2) continue;
        x0 = imin(x0, l->x0);
        y0 = imin(y0, l->y0);
    }
    const SafirRect r = { (uint16_t)x0, (uint16_t)y0, (uint16_t)(g->x1 - x0), (uint16_t)(g->y1 - y0) };
    return r;
}

/* Everything in the box, as far as the scan of the box can tell? */
static bool box_shows_all(const SafirAutoBox *a, const Line *lines, int n, bool *empty) {
    *empty = true;
    int k = 0;
    bool cut = false;
    for (int i = 0; i < n; ++i) {
        if (!lines[i].jp) continue;
        *empty = false;
        ++k;
        const int h = lines[i].y1 - lines[i].y0;
        if (a->box.y > 0 && lines[i].y0 < a->box.y + h * 2 / 5) cut = true;
        if (a->box.y + a->box.h < SCREEN_H && lines[i].y1 > a->box.y + a->box.h - h / 5) cut = true;
    }
    return !*empty && (a->loose || (!cut && k <= a->lines));
}

static bool learn(SafirAutoBox *a, const SafirOcrResult *res, const Line *lines, const Group *g) {
    if (g->y0 < AUTO_MIN_TOP || g->x0 > AUTO_MAX_LEFT) return false;
    const SafirRect t = with_name(lines, g);
    const int away = g->med * 9 / 4, dh = g->med - a->med;
    if (!a->n || g->y0 - a->top > away || a->low - g->y0 > away || (dh < 0 ? -dh : dh) > g->med / 4) { /* another place: start over */
        a->n = 0;
        a->text = t;
        a->top = a->low = (int16_t)g->y0;
        a->med = (int16_t)g->med;
        a->pitch = 0;
    }
    a->text = rect_union(a->text, t);
    if (g->y0 < a->top) a->top = (int16_t)g->y0;
    if (g->y0 > a->low) a->low = (int16_t)g->y0;
    if (g->end - g->start >= 2 && g->pitch > a->pitch) a->pitch = (int16_t)g->pitch;

    /* The same message again (scanned twice, or while it was typed out) teaches nothing new. */
    uint32_t text[SAFIR_AUTOBOX_TEXT];
    size_t len = 0;
    for (int i = g->start; i < g->end; ++i) {
        const SafirTextLine *l = &res->lines[lines[i].id];
        for (unsigned k = 0; k < l->char_count && len < SAFIR_AUTOBOX_TEXT; ++k) text[len++] = l->chars[k].codepoint;
    }
    for (int i = 0; i < a->n; ++i) {
        size_t same = 0;
        while (same < len && same < a->len[i] && text[same] == a->seen[i][same]) ++same;
        if (same == len || same == a->len[i] || safir_find_same(text, len, a->seen[i], a->len[i])) return false;
    }
    memcpy(a->seen[a->n], text, len * sizeof(text[0]));
    a->len[a->n++] = (uint8_t)len;
    if (a->n < SAFIR_AUTOBOX_SCANS) return false;
    a->n = 0;
    const SafirRect box = box_for(a->text, a->low, a->med, a->pitch ? a->pitch : a->med * 3 / 2);
    if (box.h > AUTO_MAX_H) return false;
    a->box = box;
    return true;
}

SafirAutoBoxResult safir_autobox_scan(SafirAutoBox *a, SafirRect scanned, const SafirOcrResult *res) {
    Line lines[SAFIR_MAX_LINES_PER_BOX];
    const int n = res ? collect(res, lines) : 0;
    if (a->have && same_rect(scanned, a->box)) {
        bool empty;
        if (box_shows_all(a, lines, n, &empty)) {
            a->alarms = 0;
            a->checking = false;
            return SAFIR_AUTOBOX_NONE;
        }
        a->full = true;
        a->checking = !empty;
        return SAFIR_AUTOBOX_RESCAN;
    }
    if (scanned.w < SCREEN_W || scanned.h < SCREEN_H) return SAFIR_AUTOBOX_NONE; /* a box set by hand */
    Group g;
    if (!find_group(lines, n, &g)) return SAFIR_AUTOBOX_NONE;
    if (a->have) {
        const SafirRect t = with_name(lines, &g), b = a->box;
        if (t.x >= b.x && t.y >= b.y && t.x + t.w <= b.x + b.w && t.y + t.h <= b.y + b.h) {
            const int k = jp_lines_in(lines, n, b);
            if (k > a->lines) a->lines = (uint8_t)k;
            if (a->checking && ++a->alarms >= 3) a->loose = true;
            a->checking = a->full = false;
            a->n = 0;
            return SAFIR_AUTOBOX_NONE;
        }
        a->checking = false;
        a->alarms = 0;
        /* Mostly in the box: a longer message, or a wider one. A page of text is not. */
        const int in = imin(g.y1, b.y + b.h) - imax(g.y0, b.y);
        if (in * 2 > g.y1 - g.y0 && g.y0 >= AUTO_MIN_TOP) {
            const SafirRect u = rect_union(b, box_for(t, g.y0, g.med, g.pitch));
            if (u.h <= AUTO_MAX_H) {
                a->box = u;
                const int k = jp_lines_in(lines, n, u);
                if (k > a->lines) a->lines = (uint8_t)k;
                a->full = false;
                a->n = 0;
                return SAFIR_AUTOBOX_SAVE;
            }
        }
    }
    if (!learn(a, res, lines, &g)) return SAFIR_AUTOBOX_NONE;
    a->have = true;
    a->full = a->loose = a->checking = false;
    a->alarms = 0;
    a->lines = (uint8_t)imax(3, jp_lines_in(lines, n, a->box));
    return SAFIR_AUTOBOX_SAVE;
}
