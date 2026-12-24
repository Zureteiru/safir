/*
 * core/crop/safir_jpeg_enc.c
 *
 * See include/safir_jpeg_enc.h.
 */
#include "safir_jpeg_enc.h"

#include <string.h>

static const uint8_t kZigzag[64] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* T.81 annex K.1, row by row */
static const uint8_t kQuant[2][64] = {
    { 16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57,
      69, 56, 14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64,
      81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99 },
    { 17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
      99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
      99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99 },
};

/* T.81 annex K.3: how many codes of each length, then the symbols */
static const uint8_t kDcCount[2][16] = {
    { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 },
};
static const uint8_t kDcSymbol[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t kAcCount[2][16] = {
    { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d },
    { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 },
};
static const uint8_t kAcSymbol[2][162] = {
    { 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
      0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
      0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
      0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
      0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
      0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
      0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
      0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
      0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa },
    { 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
      0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1,
      0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36,
      0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
      0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
      0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
      0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
      0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
      0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa },
};

static void flush(SafirJpegEnc *e) {
    if (e->ok && e->n) e->ok = e->write(e->user, e->out, e->n);
    e->n = 0;
}

static void byte(SafirJpegEnc *e, unsigned v) {
    if (e->n == sizeof(e->out)) flush(e);
    e->out[e->n++] = (uint8_t)v;
}

static void bytes(SafirJpegEnc *e, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; ++i) byte(e, p[i]);
}

static void marker(SafirJpegEnc *e, unsigned id, unsigned len) {
    byte(e, 0xff);
    byte(e, id);
    byte(e, len >> 8);
    byte(e, len & 255);
}

static void codes(const uint8_t count[16], const uint8_t *symbol, uint16_t *code, uint8_t *len) {
    unsigned c = 0, k = 0;
    for (unsigned l = 0; l < 16; ++l, c <<= 1)
        for (unsigned i = 0; i < count[l]; ++i, ++c, ++k) {
            code[symbol[k]] = (uint16_t)c;
            len[symbol[k]] = (uint8_t)(l + 1);
        }
}

static void table(SafirJpegEnc *e, unsigned id, const uint8_t count[16], const uint8_t *symbol, unsigned n) {
    byte(e, id);
    bytes(e, count, 16);
    bytes(e, symbol, n);
}

bool safir_jpeg_enc_begin(SafirJpegEnc *e, uint32_t w, uint32_t h, int quality, SafirJpegWrite write, void *user) {
    memset(e, 0, sizeof(*e));
    if (!w || !h || w > 65535 || h > 65535) return false;
    e->write = write;
    e->user = user;
    e->w = w;
    e->h = h;
    e->ok = true;
    quality = quality < 1 ? 1 : quality > 100 ? 100 : quality;
    const int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;

    static const uint8_t kJfif[] = { 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };
    byte(e, 0xff);
    byte(e, 0xd8);
    marker(e, 0xe0, 2 + sizeof(kJfif));
    bytes(e, kJfif, sizeof(kJfif));
    marker(e, 0xdb, 2 + 2 * 65);
    for (unsigned t = 0; t < 2; ++t) {
        byte(e, t);
        for (unsigned i = 0; i < 64; ++i) {
            int q = (kQuant[t][kZigzag[i]] * scale + 50) / 100;
            q = q < 1 ? 1 : q > 255 ? 255 : q;
            byte(e, (unsigned)q);
            e->half[t][i] = (uint16_t)(q * 4); /* the transform's values are 8 times too large */
            e->recip[t][i] = (uint32_t)((1ull << 32) / (unsigned)(q * 8)) + 1;
        }
    }
    marker(e, 0xc0, 17);
    const uint8_t frame[15] = { 8, (uint8_t)(h >> 8), (uint8_t)h, (uint8_t)(w >> 8), (uint8_t)w, 3,
                                1, 0x11, 0, 2, 0x11, 1, 3, 0x11, 1 };
    bytes(e, frame, sizeof(frame));
    marker(e, 0xc4, 2 + 2 * (17 + 12) + 2 * (17 + 162));
    for (unsigned t = 0; t < 2; ++t) {
        table(e, t, kDcCount[t], kDcSymbol, 12);
        table(e, 0x10 | t, kAcCount[t], kAcSymbol[t], 162);
        codes(kDcCount[t], kDcSymbol, e->dc_code[t], e->dc_len[t]);
        codes(kAcCount[t], kAcSymbol[t], e->ac_code[t], e->ac_len[t]);
    }
    marker(e, 0xda, 12);
    static const uint8_t kScan[10] = { 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0 };
    bytes(e, kScan, sizeof(kScan));
    return e->ok;
}

static void put_bits(SafirJpegEnc *e, uint32_t v, unsigned n) {
    e->bits = e->bits << n | v;
    e->nbits += n;
    while (e->nbits >= 8) {
        const unsigned b = (unsigned)(e->bits >> (e->nbits - 8)) & 255;
        byte(e, b);
        if (b == 255) byte(e, 0);
        e->nbits -= 8;
    }
}

/* Loeffler, Ligtenberg and Moschytz's 8-point transform with 13-bit constants. */
#define FIX(x) ((int32_t)((x) * 8192 + 0.5))
#define DOWN(x, n) (((x) + (1 << ((n) - 1))) >> (n))
static inline void dct8(int32_t *d, int step, int pre, int post) {
    const int32_t s07 = d[0] + d[7 * step], d07 = d[0] - d[7 * step];
    const int32_t s16 = d[step] + d[6 * step], d16 = d[step] - d[6 * step];
    const int32_t s25 = d[2 * step] + d[5 * step], d25 = d[2 * step] - d[5 * step];
    const int32_t s34 = d[3 * step] + d[4 * step], d34 = d[3 * step] - d[4 * step];
    const int32_t a0 = s07 + s34, a3 = s07 - s34, a1 = s16 + s25, a2 = s16 - s25;
    if (pre) {
        d[0] = (a0 + a1) * (1 << pre);
        d[4 * step] = (a0 - a1) * (1 << pre);
    } else {
        d[0] = DOWN(a0 + a1, 2);
        d[4 * step] = DOWN(a0 - a1, 2);
    }
    const int32_t z = (a2 + a3) * FIX(0.541196100);
    d[2 * step] = DOWN(z + a3 * FIX(0.765366865), post);
    d[6 * step] = DOWN(z - a2 * FIX(1.847759065), post);
    const int32_t z5 = (d34 + d16 + d25 + d07) * FIX(1.175875602);
    const int32_t z1 = -(d34 + d07) * FIX(0.899976223), z2 = -(d25 + d16) * FIX(2.562915447);
    const int32_t z3 = z5 - (d34 + d16) * FIX(1.961570560), z4 = z5 - (d25 + d07) * FIX(0.390180644);
    d[7 * step] = DOWN(d34 * FIX(0.298631336) + z1 + z3, post);
    d[5 * step] = DOWN(d25 * FIX(2.053119869) + z2 + z4, post);
    d[3 * step] = DOWN(d16 * FIX(3.072711026) + z2 + z3, post);
    d[step] = DOWN(d07 * FIX(1.501321110) + z1 + z4, post);
}

static unsigned size_of(uint32_t v) {
    unsigned n = 0;
    while (v) ++n, v >>= 1;
    return n;
}

static void block(SafirJpegEnc *e, int32_t d[64], int comp) {
    const int t = comp ? 1 : 0;
    for (int i = 0; i < 8; ++i) dct8(d + i * 8, 1, 2, 11);
    for (int i = 0; i < 8; ++i) dct8(d + i, 8, 0, 15);
    unsigned run = 0;
    for (int i = 0; i < 64; ++i) {
        const int32_t v = d[kZigzag[i]];
        const uint32_t mag = (uint32_t)(((uint64_t)((uint32_t)(v < 0 ? -v : v) + e->half[t][i]) * e->recip[t][i]) >> 32);
        int32_t q = v < 0 ? -(int32_t)mag : (int32_t)mag;
        if (i == 0) {
            const int32_t diff = q - e->dc[comp];
            e->dc[comp] = q;
            const unsigned n = size_of((uint32_t)(diff < 0 ? -diff : diff));
            put_bits(e, e->dc_code[t][n], e->dc_len[t][n]);
            if (n) put_bits(e, (uint32_t)(diff < 0 ? diff - 1 : diff) & ((1u << n) - 1), n);
            continue;
        }
        if (!q) {
            ++run;
            continue;
        }
        for (; run > 15; run -= 16) put_bits(e, e->ac_code[t][0xf0], e->ac_len[t][0xf0]);
        const unsigned n = size_of(mag > 1023 ? 1023 : mag);
        if (mag > 1023) q = v < 0 ? -1023 : 1023;
        const unsigned sym = run << 4 | n;
        put_bits(e, e->ac_code[t][sym], e->ac_len[t][sym]);
        put_bits(e, (uint32_t)(q < 0 ? q - 1 : q) & ((1u << n) - 1), n);
        run = 0;
    }
    if (run) put_bits(e, e->ac_code[t][0], e->ac_len[t][0]);
}

bool safir_jpeg_enc_rows(SafirJpegEnc *e, const uint8_t *rgbx, size_t stride) {
    if (!e->ok || e->y >= e->h) return false;
    const uint32_t rows = e->h - e->y < 8 ? e->h - e->y : 8;
    for (uint32_t x = 0; x < e->w && e->ok; x += 8) {
        int32_t c[3][64];
        for (uint32_t j = 0; j < 8; ++j) {
            const uint8_t *row = rgbx + stride * (j < rows ? j : rows - 1);
            for (uint32_t i = 0; i < 8; ++i) {
                const uint8_t *p = row + 4 * (size_t)(x + i < e->w ? x + i : e->w - 1);
                const int32_t r = p[0], g = p[1], b = p[2];
                c[0][j * 8 + i] = ((19595 * r + 38470 * g + 7471 * b + 32768) >> 16) - 128;
                c[1][j * 8 + i] = (-11059 * r - 21709 * g + 32768 * b + 32768) >> 16;
                c[2][j * 8 + i] = (32768 * r - 27439 * g - 5329 * b + 32768) >> 16;
            }
        }
        for (int k = 0; k < 3; ++k) block(e, c[k], k);
    }
    e->y += rows;
    return e->ok;
}

bool safir_jpeg_enc_end(SafirJpegEnc *e) {
    if (e->nbits) put_bits(e, (1u << (8 - e->nbits)) - 1, 8 - e->nbits);
    byte(e, 0xff);
    byte(e, 0xd9);
    flush(e);
    return e->ok && e->y >= e->h;
}
