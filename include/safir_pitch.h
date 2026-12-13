#ifndef SAFIR_PITCH_H
#define SAFIR_PITCH_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Up to three runs (low/high/low). Byte offsets keep small kana with the
 * preceding mora. っ, ん and the long vowel mark take a beat of their own. */
typedef struct {
    uint8_t end[3], count;
    bool first_high, final_drop;
} SafirPitchContour;

static inline bool safir_pitch_contour(const char *kana, const char *accent, SafirPitchContour *out) {
    if (!kana || !*kana || !accent || *accent < '0' || *accent > '9' || !out) return false;
    unsigned drop = 0;
    while (*accent >= '0' && *accent <= '9') {
        drop = drop * 10 + (unsigned)(*accent++ - '0');
        if (drop > 85) return false;
    }
    if (*accent && *accent != ',') return false;
    unsigned mora = 0, n = 0;
    bool prev = false;
    out->count = 0;
    out->first_high = drop == 1;
    const unsigned char *p = (const unsigned char *)kana;
    for (; p[n]; n += 3) {
        if (n >= 255 || p[n] != 0xe3 || (p[n+1] & 0xc0) != 0x80 || (p[n+2] & 0xc0) != 0x80) return false;
        unsigned c = 0x3000 | ((p[n+1] & 63) << 6) | (p[n+2] & 63);
        if (c >= 0x30a1 && c <= 0x30f6) c -= 0x60;
        if ((c < 0x3041 || c > 0x3096) && c != 0x30fc && c != 0x3099 && c != 0x309a) return false;
        if (mora && ((c <= 0x3049 && (c & 1)) || c == 0x3083 || c == 0x3085 ||
                     c == 0x3087 || c == 0x308e || c == 0x3099 || c == 0x309a)) continue;
        ++mora;
        bool high = drop == 1 ? mora == 1 : mora > 1 && (!drop || mora <= drop);
        if (mora > 1 && high != prev) out->end[out->count++] = (uint8_t)n;
        prev = high;
    }
    if (drop > mora) return false;
    out->end[out->count++] = (uint8_t)n;
    out->final_drop = drop == mora;
    return true;
}

/* SP01 uses little-endian offsets. Read one bucket, then check the complete key. */
static inline bool safir_pitch_lookup(FILE *f, const char *word, const char *reading, char *out, size_t cap) {
    char key[160], buf[1025];
    if (!f || !word || !reading || !out || !cap) return false;
    int len = snprintf(key, sizeof(key), "%s\t%s", word, *reading ? reading : word);
    if (len <= 0 || (size_t)len >= sizeof(key)) return false;
    uint32_t h = 2166136261u, pos[2];
    for (int i = 0; i < len; ++i) h = (h ^ (unsigned char)key[i]) * 16777619u;
    if (fseek(f, 0, SEEK_SET) || fread(buf, 1, 4, f) != 4 || memcmp(buf, "SP01", 4) ||
        fseek(f, 4 + (h >> 18) * 4, SEEK_SET) || fread(pos, 4, 2, f) != 2 ||
        pos[0] < 65544 || pos[1] <= pos[0] || pos[1] - pos[0] > 1024 || fseek(f, pos[0], SEEK_SET)) return false;
    size_t bytes = pos[1] - pos[0];
    if (fread(buf, 1, bytes, f) != bytes) return false;
    buf[bytes] = 0;
    for (char *row = buf, *end; (end = strchr(row, '\n')) != NULL; row = end + 1) {
        if (end - row <= len + 1 || row[len] != '\t' || memcmp(row, key, len)) continue;
        const char *value = row + len + 1;
        size_t n = (size_t)(end - value);
        if (n >= cap || strspn(value, "0123456789,") != n) return false;
        memcpy(out, value, n);
        out[n] = 0;
        return true;
    }
    return false;
}
#endif
