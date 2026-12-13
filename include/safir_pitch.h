#ifndef SAFIR_PITCH_H
#define SAFIR_PITCH_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Numeric downsteps or explicit Yomitan H/L patterns. Byte offsets keep small kana with the
 * preceding mora. っ, ん and the long vowel mark take a beat of their own. */
typedef struct {
    uint8_t end[85], count;
    bool first_high, final_drop, final_rise;
} SafirPitchContour;

static inline bool safir_pitch_contour(const char *kana, const char *accent, SafirPitchContour *out) {
    if (!kana || !*kana || !accent || !out) return false;
    size_t levels = strspn(accent, "HL");
    const char *pattern = accent;
    if (!levels && (*accent < '0' || *accent > '9')) return false;
    accent += levels;
    unsigned drop = 0;
    while (!levels && *accent >= '0' && *accent <= '9') {
        drop = drop * 10 + (unsigned)(*accent++ - '0');
        if (drop > 85) return false;
    }
    if (*accent && *accent != ',') return false;
    unsigned mora = 0, n = 0;
    bool prev = false;
    out->count = 0;
    out->first_high = levels ? *pattern == 'H' : drop == 1;
    const unsigned char *p = (const unsigned char *)kana;
    for (; p[n]; n += 3) {
        if (n >= 255 || p[n] != 0xe3 || (p[n+1] & 0xc0) != 0x80 || (p[n+2] & 0xc0) != 0x80) return false;
        unsigned c = 0x3000 | ((p[n+1] & 63) << 6) | (p[n+2] & 63);
        if (c >= 0x30a1 && c <= 0x30f6) c -= 0x60;
        if (c == 0x30fb && mora) continue; /* middle dot separates words, not a mora */
        if ((c < 0x3041 || c > 0x3096) && c != 0x30fc && c != 0x3099 && c != 0x309a) return false;
        if (mora && ((c <= 0x3049 && (c & 1)) || c == 0x3083 || c == 0x3085 ||
                     c == 0x3087 || c == 0x308e || c == 0x3099 || c == 0x309a)) continue;
        ++mora;
        if (levels && mora > levels) return false;
        bool high = levels ? pattern[mora-1] == 'H' :
                    drop == 1 ? mora == 1 : mora > 1 && (!drop || mora <= drop);
        if (mora > 1 && high != prev) out->end[out->count++] = (uint8_t)n;
        prev = high;
    }
    if (drop > mora || levels > mora+1) return false;
    out->end[out->count++] = (uint8_t)n;
    out->final_drop = levels ? levels > mora && prev && pattern[mora] == 'L' : drop == mora;
    out->final_rise = levels > mora && !prev && pattern[mora] == 'H';
    return true;
}

/* Some source records give a downstep beyond the end of the reading.
 * Skip only those variants, keeping the remaining choices in source order. */
static inline int safir_pitch_filter(const char *kana, char *positions) {
    int count = 0;
    char *dst = positions;
    for (char *src = positions; src && *src;) {
        char *next = strchr(src, ',');
        size_t len = next ? (size_t)(next-src) : strlen(src);
        SafirPitchContour contour;
        if (safir_pitch_contour(kana, src, &contour)) {
            if (count++) *dst++ = ',';
            memmove(dst, src, len);
            dst += len;
        }
        src = next ? next+1 : NULL;
    }
    *dst = 0;
    return count;
}

/* SP02 uses 16 hash bits instead of 14. Both versions read at most 1 KiB. */
static inline bool safir_pitch_lookup(FILE *f, const char *word, const char *reading, char *out, size_t cap) {
    char key[160], buf[1025];
    if (!f || !word || !reading || !out || !cap) return false;
    int len = snprintf(key, sizeof(key), "%s\t%s", word, *reading ? reading : word);
    if (len <= 0 || (size_t)len >= sizeof(key)) return false;
    uint32_t h = 2166136261u, pos[2];
    for (int i = 0; i < len; ++i) h = (h ^ (unsigned char)key[i]) * 16777619u;
    if (fseek(f, 0, SEEK_SET) || fread(buf, 1, 4, f) != 4) return false;
    bool large = !memcmp(buf, "SP02", 4);
    if ((!large && memcmp(buf, "SP01", 4)) ||
        fseek(f, 4 + (h >> (large ? 16 : 18)) * 4, SEEK_SET) || fread(pos, 4, 2, f) != 2 ||
        pos[0] < (large ? 262152u : 65544u) || pos[1] <= pos[0] || pos[1] - pos[0] > 1024 || fseek(f, pos[0], SEEK_SET)) return false;
    size_t bytes = pos[1] - pos[0];
    if (fread(buf, 1, bytes, f) != bytes) return false;
    buf[bytes] = 0;
    for (char *row = buf, *end; (end = strchr(row, '\n')) != NULL; row = end + 1) {
        if (end - row <= len + 1 || row[len] != '\t' || memcmp(row, key, len)) continue;
        const char *value = row + len + 1;
        size_t n = (size_t)(end - value);
        if (n >= cap || strspn(value, "0123456789,HL") != n) return false;
        memcpy(out, value, n);
        out[n] = 0;
        return true;
    }
    return false;
}
#endif
