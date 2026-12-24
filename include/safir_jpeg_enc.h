/*
 * include/safir_jpeg_enc.h
 *
 * A small baseline JPEG encoder that takes the picture 8 rows at a time and hands the file out as it
 * goes, so that a screen can be saved without room for the screen. 4:4:4: coloured text on a
 * picture keeps its edges. ITU-T T.81 with the example Huffman tables of its annex K.
 */
#ifndef SAFIR_JPEG_ENC_H
#define SAFIR_JPEG_ENC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef bool (*SafirJpegWrite)(void *user, const void *data, size_t n);

typedef struct {
    SafirJpegWrite write;
    void *user;
    uint32_t w, h, y;       /* y: rows taken so far */
    uint32_t recip[2][64];  /* 2^32 / divisor, in zigzag order */
    uint16_t half[2][64];
    uint16_t dc_code[2][12], ac_code[2][256];
    uint8_t dc_len[2][12], ac_len[2][256];
    int dc[3];
    uint64_t bits;
    unsigned nbits;
    size_t n;
    bool ok;
    uint8_t out[1024];
} SafirJpegEnc; /* about 3.5 KB */

/* quality 1..100, as libjpeg's. False when the size is not possible or a write failed. */
bool safir_jpeg_enc_begin(SafirJpegEnc *e, uint32_t w, uint32_t h, int quality, SafirJpegWrite write, void *user);
/* The next 8 rows (the last call: what is left), 4 bytes a pixel: R, G, B and one that is not read. */
bool safir_jpeg_enc_rows(SafirJpegEnc *e, const uint8_t *rgbx, size_t stride);
/* False when rows are missing or a write failed: the file is no good then. */
bool safir_jpeg_enc_end(SafirJpegEnc *e);

#ifdef __cplusplus
}
#endif
#endif
